#include "webui.hh"

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <jsc/jsc.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;

namespace webui {
namespace {

std::string jsc_to_utf8_string(JSCValue* val) {
    if (!val || jsc_value_is_undefined(val) || jsc_value_is_null(val)) {
        return {};
    }
    if (jsc_value_is_string(val)) {
        char* s = jsc_value_to_string(val);
        std::string out = s ? s : "";
        g_free(s);
        return out;
    }
    char* json = jsc_value_to_json(val, 0);
    std::string out = json ? json : "";
    g_free(json);
    return out;
}

// Injects _native_call(name, argsArray) before every page runs
constexpr const char* kBootstrapJs = R"JS(
(() => {
  if (window._native_call) return;
  window._native_call = (name, args = []) => {
    const arr = Array.isArray(args) ? args.map(String) : [String(args)];
    const h = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.__webui_call;
    if (!h) {
      console.error("WebKit bridge handler missing");
      return;
    }
    h.postMessage(JSON.stringify({ name: String(name), args: arr }));
  };
})();
)JS";

// Minimal JSON parser for {"name":"...","args":["...","..."]}
bool parse_call_json(std::string_view src, std::string& out_name, std::vector<std::string>& out_args) {
    out_name.clear();
    out_args.clear();

    auto read_string = [&](size_t& pos, std::string& dst) -> bool {
        pos = src.find('"', pos);
        if (pos == std::string_view::npos) return false;
        ++pos;
        dst.clear();
        while (pos < src.size()) {
            char c = src[pos++];
            if (c == '\\' && pos < src.size()) {
                char e = src[pos++];
                switch (e) {
                    case '"': dst.push_back('"'); break;
                    case '\\': dst.push_back('\\'); break;
                    case 'n': dst.push_back('\n'); break;
                    case 'r': dst.push_back('\r'); break;
                    case 't': dst.push_back('\t'); break;
                    default: dst.push_back(e); break;
                }
            } else if (c == '"') {
                return true;
            } else {
                dst.push_back(c);
            }
        }
        return false;
    };

    auto name_key = src.find("\"name\"");
    if (name_key == std::string_view::npos) return false;
    size_t pos = src.find(':', name_key + 6);
    if (pos == std::string_view::npos || !read_string(pos, out_name)) return false;

    auto args_key = src.find("\"args\"");
    if (args_key == std::string_view::npos) return true;
    pos = src.find('[', args_key + 6);
    if (pos == std::string_view::npos) return false;
    ++pos;

    while (pos < src.size()) {
        while (pos < src.size() && (src[pos] == ' ' || src[pos] == ',' || src[pos] == '\n' || src[pos] == '\r' || src[pos] == '\t')) {
            ++pos;
        }
        if (pos >= src.size() || src[pos] == ']') break;
        std::string item;
        if (!read_string(pos, item)) return false;
        out_args.push_back(std::move(item));
    }
    return true;
}

} // namespace

struct Window::Impl {
    struct SyncEvalState {
        GMainLoop* loop = nullptr;
        bool done = false;
        bool timed_out = false;
        std::string value;
        std::string error;
    };

    int timeout_ms = 5000;
    int page_loaded_delay_ms = 0;
    int auto_page_load_delay_ms = 0;
    int auto_quit_delay_ms = 0;

    GtkWidget* window = nullptr;
    WebKitWebView* webview = nullptr;
    WebKitUserContentManager* ucm = nullptr;

    std::mutex mtx;
    std::unordered_map<std::string, Callback> callbacks;
    LoadCallback on_page_loaded;
    bool saw_load_finished = false;
    bool loaded_scheduled_for_nav = false;
    std::string last_err;

    SyncEvalState* active_eval = nullptr;
    guint quit_idle_id = 0;
    guint page_loaded_timer_id = 0;
    guint auto_page_load_timer_id = 0;
    guint auto_quit_timer_id = 0;

    std::atomic<bool> ready{false};
    std::atomic<bool> running{false};
    std::atomic<bool> visible{true};
    std::atomic<bool> debug_enabled{false};
    std::atomic<bool> destroyed{false};
    std::atomic<bool> dtor_done{false};
    std::atomic<bool> quit_requested{false};

    void set_error(std::string msg) {
        std::lock_guard<std::mutex> lock(mtx);
        last_err = std::move(msg);
    }

    void log_debug(std::string_view msg) const {
        if (debug_enabled.load()) {
            std::fprintf(stderr, "[webui] %.*s\n",
                         static_cast<int>(msg.size()), msg.data());
        }
    }

    void apply_devtools() {
        if (!webview) return;
        WebKitSettings* settings = webkit_web_view_get_settings(webview);
        webkit_settings_set_enable_developer_extras(
            settings, debug_enabled.load() ? TRUE : FALSE);
        webkit_web_view_set_settings(webview, settings);
    }

    void disconnect_signals() {
        if (webview && WEBKIT_IS_WEB_VIEW(webview)) {
            g_signal_handlers_disconnect_by_data(webview, this);
        }
        if (ucm && WEBKIT_IS_USER_CONTENT_MANAGER(ucm)) {
            g_signal_handlers_disconnect_by_data(ucm, this);
        }
    }

    void cancel_pending_timers() {
        std::lock_guard<std::mutex> lock(mtx);
        if (page_loaded_timer_id != 0) {
            g_source_remove(page_loaded_timer_id);
            page_loaded_timer_id = 0;
        }
        if (auto_page_load_timer_id != 0) {
            g_source_remove(auto_page_load_timer_id);
            auto_page_load_timer_id = 0;
        }
        if (auto_quit_timer_id != 0) {
            g_source_remove(auto_quit_timer_id);
            auto_quit_timer_id = 0;
        }
        if (quit_idle_id != 0) {
            g_source_remove(quit_idle_id);
            quit_idle_id = 0;
        }
        if (active_eval && active_eval->loop && g_main_loop_is_running(active_eval->loop)) {
            active_eval->timed_out = true;
            g_main_loop_quit(active_eval->loop);
        }
    }

    void arm_auto_page_load_timer() {
        LoadCallback cb;
        int delay_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (auto_page_load_timer_id != 0) {
                g_source_remove(auto_page_load_timer_id);
                auto_page_load_timer_id = 0;
            }
            delay_ms = std::max(0, auto_page_load_delay_ms);
            if (delay_ms <= 0 || !on_page_loaded || loaded_scheduled_for_nav) return;

            cb = on_page_loaded;
            struct AutoLoadCtx {
                Impl* impl;
                LoadCallback cb;
            };
            auto* ctx = new AutoLoadCtx{this, std::move(cb)};
            auto_page_load_timer_id = g_timeout_add(
                static_cast<guint>(delay_ms),
                [](gpointer user_data) -> gboolean {
                    auto* d = static_cast<AutoLoadCtx*>(user_data);
                    Impl* self = d->impl;
                    LoadCallback callback = std::move(d->cb);
                    delete d;

                    if (!self) return G_SOURCE_REMOVE;
                    {
                        std::lock_guard<std::mutex> guard(self->mtx);
                        self->auto_page_load_timer_id = 0;
                        if (self->loaded_scheduled_for_nav || !self->ready.load() ||
                            self->destroyed.load() || self->quit_requested.load()) {
                            return G_SOURCE_REMOVE;
                        }
                        self->loaded_scheduled_for_nav = true;
                        if (self->page_loaded_timer_id != 0) {
                            g_source_remove(self->page_loaded_timer_id);
                            self->page_loaded_timer_id = 0;
                        }
                    }
                    self->log_debug("auto_page_load deadline reached; firing page_loaded");
                    self->invoke_page_loaded_callback(callback);
                    return G_SOURCE_REMOVE;
                },
                ctx);
        }
    }

    void arm_auto_quit_timer() {
        int delay_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (auto_quit_timer_id != 0) {
                g_source_remove(auto_quit_timer_id);
                auto_quit_timer_id = 0;
            }
            delay_ms = std::max(0, auto_quit_delay_ms);
            if (delay_ms <= 0) return;

            auto_quit_timer_id = g_timeout_add(
                static_cast<guint>(delay_ms),
                [](gpointer user_data) -> gboolean {
                    auto* self = static_cast<Impl*>(user_data);
                    if (!self) return G_SOURCE_REMOVE;
                    {
                        std::lock_guard<std::mutex> guard(self->mtx);
                        self->auto_quit_timer_id = 0;
                    }
                    if (!self->destroyed.load() && !self->quit_requested.load()) {
                        self->log_debug("auto-quit timer expired");
                        self->quit_requested.store(true);
                        self->running.store(false);
                        self->ready.store(false);
                        self->cancel_pending_timers();
                        self->destroy_gtk_window_once();
                        if (gtk_main_level() > 0) {
                            gtk_main_quit();
                        }
                    }
                    return G_SOURCE_REMOVE;
                },
                this);
        }
    }

    void destroy_gtk_window_once() {
        if (destroyed.exchange(true)) return;
        ready.store(false);
        running.store(false);
        visible.store(false);
        disconnect_signals();

        GtkWidget* win = window;
        window = nullptr;
        webview = nullptr;

        if (win && GTK_IS_WIDGET(win)) {
            gtk_widget_hide(win);
            gtk_widget_destroy(win);
        }
        ucm = nullptr;
    }

    static void on_destroy(GtkWidget*, gpointer data) {
        auto* self = static_cast<Impl*>(data);
        self->quit_requested.store(true);
        self->cancel_pending_timers();
        self->destroy_gtk_window_once();
        if (gtk_main_level() > 0) {
            gtk_main_quit();
        }
    }

    void invoke_page_loaded_callback(LoadCallback cb) {
        if (!cb) return;
        try {
            cb();
        } catch (const std::exception& e) {
            set_error(e.what());
            log_debug(std::string("page_loaded error: ") + e.what());
        }
    }

    void maybe_fire_page_loaded(WebKitWebView* web_view) {
        if (!web_view || !ready.load() || destroyed.load() || quit_requested.load()) return;
        if (webkit_web_view_get_estimated_load_progress(web_view) < 1.0) return;

        LoadCallback cb;
        int delay_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (!saw_load_finished || loaded_scheduled_for_nav || !on_page_loaded) return;
            loaded_scheduled_for_nav = true;
            if (auto_page_load_timer_id != 0) {
                g_source_remove(auto_page_load_timer_id);
                auto_page_load_timer_id = 0;
            }
            cb = on_page_loaded;
            delay_ms = std::max(0, page_loaded_delay_ms);

            if (delay_ms > 0) {
                if (page_loaded_timer_id != 0) {
                    g_source_remove(page_loaded_timer_id);
                    page_loaded_timer_id = 0;
                }
                struct DelayedCtx {
                    Impl* impl;
                    LoadCallback cb;
                };
                auto* ctx = new DelayedCtx{this, std::move(cb)};
                page_loaded_timer_id = g_timeout_add(
                    static_cast<guint>(delay_ms),
                    [](gpointer user_data) -> gboolean {
                        auto* d = static_cast<DelayedCtx*>(user_data);
                        Impl* self = d->impl;
                        LoadCallback callback = std::move(d->cb);
                        delete d;

                        if (!self) return G_SOURCE_REMOVE;
                        {
                            std::lock_guard<std::mutex> guard(self->mtx);
                            self->page_loaded_timer_id = 0;
                        }
                        if (self->ready.load() && !self->destroyed.load() && !self->quit_requested.load()) {
                            self->invoke_page_loaded_callback(callback);
                        }
                        return G_SOURCE_REMOVE;
                    },
                    ctx);
                return;
            }
        }

        invoke_page_loaded_callback(cb);
    }

    static void on_load_changed(WebKitWebView* web_view,
                               WebKitLoadEvent load_event,
                               gpointer data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->ready.load() || self->destroyed.load() || self->quit_requested.load()) return;

        if (load_event == WEBKIT_LOAD_STARTED) {
            {
                std::lock_guard<std::mutex> lock(self->mtx);
                if (self->page_loaded_timer_id != 0) {
                    g_source_remove(self->page_loaded_timer_id);
                    self->page_loaded_timer_id = 0;
                }
                self->saw_load_finished = false;
                self->loaded_scheduled_for_nav = false;
            }
            self->arm_auto_page_load_timer();
            return;
        }
        if (load_event == WEBKIT_LOAD_FINISHED) {
            {
                std::lock_guard<std::mutex> lock(self->mtx);
                self->saw_load_finished = true;
            }
            self->maybe_fire_page_loaded(web_view);
        }
    }

    static void on_progress_changed(WebKitWebView* web_view,
                                    GParamSpec*,
                                    gpointer data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->ready.load() || self->destroyed.load() || self->quit_requested.load()) return;
        if (webkit_web_view_get_estimated_load_progress(web_view) >= 1.0) {
            self->maybe_fire_page_loaded(web_view);
        }
    }

    static void on_load_failed(WebKitWebView*,
                               WebKitLoadEvent,
                               gchar* failing_uri,
                               GError* error,
                               gpointer data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->ready.load() || self->destroyed.load()) return;
        std::string msg = "Load failed";
        if (failing_uri) msg += std::string(" for ") + failing_uri;
        if (error && error->message) msg += std::string(": ") + error->message;
        self->set_error(msg);
        self->log_debug(msg);
    }

    struct PendingCall {
        Impl* impl;
        std::string name;
        std::vector<std::string> args;
    };

    static gboolean run_callback_idle(gpointer data) {
        auto* call = static_cast<PendingCall*>(data);
        if (!call->impl || !call->impl->ready.load() || call->impl->destroyed.load()) {
            delete call;
            return G_SOURCE_REMOVE;
        }
        Callback cb;
        {
            std::lock_guard<std::mutex> lock(call->impl->mtx);
            auto it = call->impl->callbacks.find(call->name);
            if (it != call->impl->callbacks.end()) cb = it->second;
        }
        if (cb) {
            try {
                cb(call->args);
            } catch (const std::exception& e) {
                call->impl->set_error(e.what());
                call->impl->log_debug("callback error in '" + call->name + "': " + e.what());
            }
        } else {
            call->impl->set_error("Unknown JS function: " + call->name);
            call->impl->log_debug("unknown JS function: " + call->name);
        }
        delete call;
        return G_SOURCE_REMOVE;
    }

    static void on_native_call(WebKitUserContentManager*,
                               WebKitJavascriptResult* result,
                               gpointer data) {
        auto* self = static_cast<Impl*>(data);
        if (!self->ready.load() || self->destroyed.load() || self->quit_requested.load() || !result) {
            self->log_debug("on_native_call ignored (not ready or null result)");
            return;
        }

        JSCValue* value = webkit_javascript_result_get_js_value(result);
        if (!value || !JSC_IS_VALUE(value) || !jsc_value_is_string(value)) {
            self->log_debug("on_native_call received non-string or invalid JSCValue");
            return;
        }

        char* raw = jsc_value_to_string(value);
        if (!raw) return;

        auto* call = new PendingCall{self, {}, {}};
        bool ok = parse_call_json(raw, call->name, call->args);
        g_free(raw);

        if (!ok) {
            self->set_error("Invalid _native_call payload");
            self->log_debug("invalid _native_call payload");
            delete call;
            return;
        }
        g_idle_add(run_callback_idle, call);
    }

    static void on_eval_done(GObject* source, GAsyncResult* res, gpointer data) {
        auto* st = static_cast<SyncEvalState*>(data);
        if (st->timed_out) {
            GError* ignored = nullptr;
            JSCValue* val = webkit_web_view_evaluate_javascript_finish(
                WEBKIT_WEB_VIEW(source), res, &ignored);
            if (val) g_object_unref(val);
            if (ignored) g_error_free(ignored);
            delete st;
            return;
        }

        GError* err = nullptr;
        JSCValue* val = webkit_web_view_evaluate_javascript_finish(
            WEBKIT_WEB_VIEW(source), res, &err);
        if (err) {
            st->error = err->message ? err->message : "JS execution error";
            g_error_free(err);
        } else {
            st->value = jsc_to_utf8_string(val);
            if (val) g_object_unref(val);
        }
        st->done = true;
        if (st->loop && g_main_loop_is_running(st->loop)) {
            g_main_loop_quit(st->loop);
        }
    }

    static gboolean on_eval_timeout(gpointer data) {
        auto* st = static_cast<SyncEvalState*>(data);
        st->timed_out = true;
        st->error = "JS execution timed out";
        if (st->loop && g_main_loop_is_running(st->loop)) {
            g_main_loop_quit(st->loop);
        }
        return G_SOURCE_REMOVE;
    }

    std::string eval_sync(const std::string& script) {
        if (!ready.load() || destroyed.load() || !webview) {
            throw BridgeError("WebKit window is not initialized");
        }

        auto* st = new SyncEvalState{};
        st->loop = g_main_loop_new(nullptr, FALSE);
        {
            std::lock_guard<std::mutex> lock(mtx);
            active_eval = st;
        }

        guint timer_id = g_timeout_add(static_cast<guint>(timeout_ms), on_eval_timeout, st);
        webkit_web_view_evaluate_javascript(
            webview, script.c_str(), static_cast<gssize>(script.size()),
            nullptr, nullptr, nullptr, on_eval_done, st);

        g_main_loop_run(st->loop);

        if (!st->timed_out) {
            g_source_remove(timer_id);
        }
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (active_eval == st) {
                active_eval = nullptr;
            }
        }
        g_main_loop_unref(st->loop);

        std::string err = st->error;
        std::string out = st->value;
        if (!st->timed_out) {
            delete st;
        }

        if (!err.empty()) {
            set_error(err);
            log_debug("eval_sync error: " + err);
            throw BridgeError(err);
        }
        return out;
    }
};

Window::Window(std::string title,
               int width,
               int height,
               std::string cookie_path,
               int js_timeout_ms,
               bool debug)
    : impl_(std::make_unique<Impl>()) {
    impl_->timeout_ms = js_timeout_ms > 0 ? js_timeout_ms : 5000;
    impl_->debug_enabled.store(debug);

    if (!gtk_init_check(nullptr, nullptr)) {
        impl_->set_error("gtk_init_check failed (check DISPLAY / Wayland session)");
        impl_->log_debug("gtk_init_check failed (check DISPLAY / Wayland session)");
        return;
    }

    impl_->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(impl_->window), title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(impl_->window), width, height);
    g_signal_connect(impl_->window, "destroy", G_CALLBACK(Impl::on_destroy), impl_.get());

    impl_->ucm = webkit_user_content_manager_new();

    WebKitUserScript* boot = webkit_user_script_new(
        kBootstrapJs,
        WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        nullptr,
        nullptr);
    webkit_user_content_manager_add_script(impl_->ucm, boot);
    webkit_user_script_unref(boot);

    webkit_user_content_manager_register_script_message_handler(impl_->ucm, "__webui_call");
    g_signal_connect(impl_->ucm, "script-message-received::__webui_call",
                     G_CALLBACK(Impl::on_native_call), impl_.get());

    impl_->webview = WEBKIT_WEB_VIEW(
        webkit_web_view_new_with_user_content_manager(impl_->ucm));

    impl_->apply_devtools();

    if (!cookie_path.empty()) {
        std::error_code ec;
        fs::path p(cookie_path);
        fs::path dir = p.parent_path();
        if (!dir.empty()) {
            if (fs::exists(dir, ec) && !fs::is_directory(dir, ec)) {
                ec = std::make_error_code(std::errc::not_a_directory);
            } else if (!ec) {
                fs::create_directories(dir, ec);
            }
        }
        if (!ec) {
            WebKitWebsiteDataManager* data_mgr = webkit_web_view_get_website_data_manager(impl_->webview);
            WebKitCookieManager* cookies = webkit_website_data_manager_get_cookie_manager(data_mgr);
            webkit_cookie_manager_set_persistent_storage(
                cookies, cookie_path.c_str(), WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
        } else {
            impl_->set_error("Cookie dir error: " + ec.message());
            impl_->log_debug("cookie dir error: " + ec.message());
        }
    }

    g_signal_connect(impl_->webview, "load-changed", G_CALLBACK(Impl::on_load_changed), impl_.get());
    g_signal_connect(impl_->webview, "notify::estimated-load-progress",
                     G_CALLBACK(Impl::on_progress_changed), impl_.get());
    g_signal_connect(impl_->webview, "load-failed", G_CALLBACK(Impl::on_load_failed), impl_.get());

    gtk_container_add(GTK_CONTAINER(impl_->window), GTK_WIDGET(impl_->webview));
    impl_->ready.store(true);
}

Window::~Window() {
    if (!impl_) return;
    if (impl_->dtor_done.exchange(true)) return;

    impl_->quit_requested.store(true);
    impl_->cancel_pending_timers();
    impl_->destroy_gtk_window_once();
    impl_.reset();
}

void Window::create_function(std::string name, Callback cb) {
    if (name.empty() || !cb) {
        throw BridgeError("create_function requires a non-empty name and callback");
    }
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->callbacks[std::move(name)] = std::move(cb);
}

void Window::page_loaded(LoadCallback cb, int delay_ms) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->on_page_loaded = std::move(cb);
    impl_->page_loaded_delay_ms = std::max(0, delay_ms);
}

void Window::set_page_loaded_delay(int delay_ms) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->page_loaded_delay_ms = std::max(0, delay_ms);
}

int Window::page_loaded_delay() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->page_loaded_delay_ms;
}

void Window::set_auto_page_load(int timeout_ms) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->auto_page_load_delay_ms = std::max(0, timeout_ms);
    if (impl_->auto_page_load_delay_ms == 0 && impl_->auto_page_load_timer_id != 0) {
        g_source_remove(impl_->auto_page_load_timer_id);
        impl_->auto_page_load_timer_id = 0;
    }
}

int Window::auto_page_load_ms() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->auto_page_load_delay_ms;
}

void Window::set_auto_quit_ms(int timeout_ms) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->auto_quit_delay_ms = std::max(0, timeout_ms);
}

int Window::auto_quit_ms() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->auto_quit_delay_ms;
}

void Window::execute_js(std::string_view script) {
    if (!impl_->ready.load() || impl_->destroyed.load() || !impl_->webview) {
        throw BridgeError("WebKit window is not initialized");
    }
    struct EvalCtx {
        Impl* impl;
        std::string script;
    };
    auto* ctx = new EvalCtx{impl_.get(), std::string(script)};

    webkit_web_view_evaluate_javascript(
        impl_->webview,
        ctx->script.c_str(),
        static_cast<gssize>(ctx->script.size()),
        nullptr,
        nullptr,
        nullptr,
        [](GObject* src, GAsyncResult* res, gpointer user_data) {
            auto* c = static_cast<EvalCtx*>(user_data);
            GError* err = nullptr;
            JSCValue* val = webkit_web_view_evaluate_javascript_finish(
                WEBKIT_WEB_VIEW(src), res, &err);
            if (err) {
                if (c->impl && c->impl->ready.load() && !c->impl->destroyed.load()) {
                    c->impl->set_error(err->message ? err->message : "execute_js error");
                    c->impl->log_debug(std::string("execute_js error: ") +
                                         (err->message ? err->message : "unknown"));
                }
                g_error_free(err);
            }
            if (val) g_object_unref(val);
            delete c;
        },
        ctx);
}

std::string Window::execute_js_and_get(std::string_view expression) {
    std::string script = "(" + std::string(expression) + ")";
    return impl_->eval_sync(script);
}

std::string Window::execute_js_and_get_complex(std::string_view body) {
    std::string script = "(() => {\n" + std::string(body) + "\n})()";
    return impl_->eval_sync(script);
}

void Window::load_html(std::string_view html, std::string_view base_uri) {
    if (!impl_->ready.load() || impl_->destroyed.load() || !impl_->webview) {
        throw BridgeError("WebKit window is not initialized");
    }
    const bool all_whitespace = std::all_of(html.begin(), html.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });
    if (html.empty() || all_whitespace) {
        throw BridgeError("HTML string is empty");
    }
    std::string html_copy(html);
    std::string uri_copy(base_uri.empty() ? "app://localhost/" : base_uri);
    webkit_web_view_load_html(impl_->webview, html_copy.c_str(), uri_copy.c_str());
}

void Window::load_url(std::string_view url) {
    if (!impl_->ready.load() || impl_->destroyed.load() || !impl_->webview) {
        throw BridgeError("WebKit window is not initialized");
    }
    if (url.empty()) {
        throw BridgeError("URL is empty");
    }
    std::string url_copy(url);
    webkit_web_view_load_uri(impl_->webview, url_copy.c_str());
}

void Window::show() {
    impl_->visible.store(true);
    if (!impl_->ready.load() || impl_->destroyed.load() || impl_->quit_requested.load() || !impl_->window) return;

    Impl* self = impl_.get();
    g_idle_add([](gpointer data) -> gboolean {
        auto* impl = static_cast<Impl*>(data);
        if (impl->ready.load() && !impl->destroyed.load() && !impl->quit_requested.load() &&
            impl->window && GTK_IS_WIDGET(impl->window) && impl->visible.load()) {
            gtk_widget_show_all(impl->window);
        }
        return G_SOURCE_REMOVE;
    }, self);
}

void Window::hide() {
    impl_->visible.store(false);
    if (!impl_->ready.load() || impl_->destroyed.load() || impl_->quit_requested.load() || !impl_->window) return;

    Impl* self = impl_.get();
    g_idle_add([](gpointer data) -> gboolean {
        auto* impl = static_cast<Impl*>(data);
        if (impl->ready.load() && !impl->destroyed.load() && !impl->quit_requested.load() &&
            impl->window && GTK_IS_WIDGET(impl->window) && !impl->visible.load()) {
            gtk_widget_hide(impl->window);
        }
        return G_SOURCE_REMOVE;
    }, self);
}

bool Window::is_visible() const noexcept {
    return impl_->visible.load();
}

void Window::set_debug(bool enabled) {
    impl_->debug_enabled.store(enabled);
    if (impl_->ready.load() && !impl_->destroyed.load()) {
        impl_->apply_devtools();
    }
}

bool Window::debug() const noexcept {
    return impl_->debug_enabled.load();
}

void Window::run() {
    if (!impl_->ready.load() || impl_->destroyed.load() || impl_->quit_requested.load() || !impl_->window) {
        throw BridgeError("Cannot run uninitialized window (check DISPLAY)");
    }
    impl_->running.store(true);
    if (impl_->visible.load()) {
        gtk_widget_show_all(impl_->window);
    } else {
        gtk_widget_hide(impl_->window);
    }
    impl_->arm_auto_quit_timer();
    gtk_main();
}

void Window::quit() {
    if (impl_->quit_requested.exchange(true)) return;
    impl_->running.store(false);
    impl_->ready.store(false);

    Impl* self = impl_.get();
    std::lock_guard<std::mutex> lock(self->mtx);
    if (self->quit_idle_id != 0) return;

    self->quit_idle_id = g_idle_add([](gpointer data) -> gboolean {
        auto* impl = static_cast<Impl*>(data);
        {
            std::lock_guard<std::mutex> guard(impl->mtx);
            impl->quit_idle_id = 0;
        }
        impl->cancel_pending_timers();
        impl->destroy_gtk_window_once();
        if (gtk_main_level() > 0) {
            gtk_main_quit();
        }
        return G_SOURCE_REMOVE;
    }, self);
}

bool Window::last_error(std::string& out) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (impl_->last_err.empty()) return false;
    out = impl_->last_err;
    return true;
}

} // namespace webui
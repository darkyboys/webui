#pragma once

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace webui {

class BridgeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Window {
public:
    using Callback = std::function<void(const std::vector<std::string>&)>;

    Window(std::string title,
           int width,
           int height,
           std::string cookie_path = {},
           int js_timeout_ms = 5000,
           bool debug = false);
    ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window&&) = delete;

    void create_function(std::string name, Callback cb);

    void execute_js(std::string_view script);
    std::string execute_js_and_get(std::string_view expression);
    std::string execute_js_and_get_complex(std::string_view body);

    void load_html(std::string_view html, std::string_view base_uri = {});
    void load_url(std::string_view url);

    void show();
    void hide();
    bool is_visible() const noexcept;

    void set_debug(bool enabled);
    bool debug() const noexcept;

    void run();
    void quit();

    bool last_error(std::string& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace webui
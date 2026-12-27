# webui

A lightweight C++17 desktop UI wrapper over **GTK 3** and **WebKitGTK 4.1** (`webkit2gtk-4.1` + JavaScriptCore), giving you a simple `webui::Window` API with bidirectional JS ↔ C++ calls, optional SQLite cookie persistence, visibility controls, and debug/inspector support.

## How It Works

- **Bootstrap Bridge (`JS -> C++`):** Injects `window._native_call(name, args)` at document start via `WebKitUserContentManager`, posting JSON payloads to `__webui_call`. `webui.cc` unwraps `WebKitJavascriptResult*` with `webkit_javascript_result_get_js_value`, parses the payload, and dispatches callbacks on the GTK main loop via `g_idle_add`.
- **Execution (`C++ -> JS`):**
  - `execute_js()` fires async JavaScript via `webkit_web_view_evaluate_javascript`.
  - `execute_js_and_get()` / `execute_js_and_get_complex()` wrap expressions or IIFE bodies and wait on a `GMainLoop` with a configurable timeout (`js_timeout_ms`).
- **Lifecycle & Safety:** Guards `gtk_main_quit()` with an atomic `quit()` exchange and `gtk_main_level() > 0`, validates cookie parent directories against non-directory collisions, rejects empty/whitespace-only HTML, and tracks the latest error in `last_error()`.
- **Visibility & Debug:** Windows start visible by default (`show()` / `hide()` / `is_visible()` are idle-safe). When `debug = true`, WebKit Developer Extras (Inspector) and `[webui]` stderr diagnostics are enabled.

## Build & Run

```bash
git clone [https://github.com/darkyboys/webui](https://github.com/darkyboys/webui)
cd webui
make webui.o   # Just to build the lib
make test      # Build and run the smoke test
make stress    # Build and run the pressure test suite
```

### Dependencies

- C++17 compiler (`g++` / `clang++`)
- `pkg-config`
- `gtk+-3.0`
- `webkit2gtk-4.1`

## Quick Example

```cpp
#include "webui.hh"
#include <iostream>

int main() {
    try {
        webui::Window win("webui demo", 640, 480, "cookies/app.db", 5000, true);

        win.create_function("greet", [&win](const std::vector<std::string>& args) {
            std::string name = args.empty() ? "world" : args[0];
            win.execute_js("(() => { document.getElementById('out').textContent = 'Hi, " + name + "!'; })();");
        });

        win.load_html(R"HTML(
<!doctype html>
<html>
  <body>
    <div id="out">Waiting...</div>
    <script>
      window.addEventListener('DOMContentLoaded', () => {
        _native_call('greet', ['goblin']);
      });
    </script>
  </body>
</html>
        )HTML");

        win.run();
    } catch (const webui::BridgeError& e) {
        std::cerr << "WebUI error: " << e.what() << '\n';
        return 1;
    }
}
```

## API Docs

### `webui::BridgeError`

Inherits from `std::runtime_error`. Thrown for invalid arguments, empty/whitespace HTML or URLs, uninitialized window operations, and synchronous JS evaluation/timeout errors.

### `webui::Window`

| Signature | Description |
| --- | --- |
| `Window(std::string title, int width, int height, std::string cookie_path = {}, int js_timeout_ms = 5000, bool debug = false)` | Initializes GTK 3, WebKitGTK 4.1, bridge script injection, optional SQLite cookie storage, and dev tools. Non-copyable and non-movable. |
| `void create_function(std::string name, Callback cb)` | Registers a C++ `std::function<void(const std::vector<std::string>&)>` callable from JS via `_native_call(name, args)`. |
| `void execute_js(std::string_view script)` | Asynchronously evaluates JavaScript; errors are recorded to `last_error()` and logged in debug mode. |
| `std::string execute_js_and_get(std::string_view expression)` | Evaluates `(expression)` synchronously with timeout and returns the result as UTF-8. |
| `std::string execute_js_and_get_complex(std::string_view body)` | Wraps `body` in `(() => { ... })()`, evaluates synchronously with timeout, and returns the result. |
| `void load_html(std::string_view html, std::string_view base_uri = {})` | Loads HTML content (defaults `base_uri` to `app://localhost/`). Throws `BridgeError` on empty or whitespace-only input. |
| `void load_url(std::string_view url)` | Navigates the web view to `url`. Throws `BridgeError` on empty input. |
| `void show()` | Marks the window visible and shows it on the GTK main loop (default state). |
| `void hide()` | Marks the window hidden and hides it without stopping the main loop. |
| `bool is_visible() const noexcept` | Returns the current visibility state. |
| `void set_debug(bool enabled)` | Toggles WebKit Developer Extras and `[webui]` stderr logging. |
| `bool debug() const noexcept` | Returns whether debug mode is enabled. |
| `void run()` | Applies initial visibility, shows the window if visible, and enters `gtk_main()`. |
| `void quit()` | Thread-safely requests `gtk_main_quit()` if a main loop is active. |
| `bool last_error(std::string& out) const` | Copies the latest recorded error into `out` and returns `true` if non-empty. |

## License

[CC0 1.0 Universal](https://creativecommons.org/publicdomain/zero/1.0/) (Public Domain Dedication).
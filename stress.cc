#include "webui.hh"

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

int main() {
    auto t0 = Clock::now();
    std::atomic<int> native_calls{0};
    std::atomic<int> bad_payload_calls{0};

    try {
        webui::Window win("WebUI Pressure Test", 640, 480, "stress_cookies/cookies.db", 1500, true);
        win.create_function("ping", [&](const std::vector<std::string>& args) {
            int n = ++native_calls;
            if (n % 100 == 0) {
                std::cout << "[stress] received " << n << " calls (last arg0="
                          << (args.empty() ? "<empty>" : args[0].substr(0, 32)) << ")\n";
            }
        });

        win.create_function("run_suite", [&](const std::vector<std::string>&) {
            std::cout << "[stress] starting suite...\n";

            // 1. Fire-and-forget JS storm + intentional error
            for (int i = 0; i < 300; ++i) {
                win.execute_js("document.getElementById('counter').textContent = '" + std::to_string(i) + "';");
            }
            win.execute_js("this_will_throw_reference_error();");

            // 2. Sync eval throughput + large payload
            auto s1 = Clock::now();
            for (int i = 0; i < 100; ++i) {
                auto v = win.execute_js_and_get("document.getElementById('counter').textContent");
                if (v.empty()) {
                    std::cerr << "[FAIL] empty counter at iter " << i << "\n";
                }
            }
            auto s2 = Clock::now();
            std::cout << "[stress] 100 sync evals took "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(s2 - s1).count()
                      << " ms\n";

            // 3. Complex eval + edge cases (quotes, newlines, unicode, thrown JS error)
            try {
                auto complex = win.execute_js_and_get_complex(R"JS(
const el = document.getElementById('box');
el.dataset.blob = 'line1\nline2 "quoted" \\ slash 🚀 [a,b]';
return JSON.stringify({ ok: true, blob: el.dataset.blob });
                )JS");
                std::cout << "[stress] complex eval: " << complex << "\n";
            } catch (const webui::BridgeError& e) {
                std::cout << "[caught] complex eval error: " << e.what() << "\n";
            }

            try {
                (void)win.execute_js_and_get("(() => { throw new Error('boom'); })()");
                std::cerr << "[FAIL] expected JS error did not throw\n";
            } catch (const webui::BridgeError& e) {
                std::cout << "[caught] expected JS throw: " << e.what() << "\n";
            }

            // 4. Timeout test (intentional slow/blocking-style promise? No, tight loop or non-resolving)
            try {
                win.execute_js_and_get_complex(R"JS(
let x = 0;
for (let i = 0; i < 5e7; i++) x += i;
return String(x);
                )JS");
            } catch (const webui::BridgeError& e) {
                std::cout << "[caught] cpu/timeout test: " << e.what() << "\n";
            }

            // 5. Parser trap test: payload with escaped quotes/commas/brackets
            win.execute_js(R"JS(
_native_call("ping", [
  'a,b,c',
  'quote "inside" string',
  'bracket ] and [ inside',
  'line\nbreak'
]);
            )JS");

            // 6. Unknown function test
            win.execute_js(R"JS(_native_call("does_not_exist", ["1"]);)JS");

            // 7. Cross-thread quit race test
            std::thread killer([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                win.quit();
            });
            killer.join();
        });

        // 8. Invalid load tests (expect BridgeError)
        for (const char* bad : {"", "   "}) {
            try {
                win.load_html(bad);
                std::cerr << "[FAIL] empty load_html did not throw\n";
            } catch (const webui::BridgeError& e) {
                std::cout << "[caught] empty html: " << e.what() << "\n";
            }
        }

        win.load_html(R"HTML(
<!doctype html>
<html>
  <body>
    <div id="counter">0</div>
    <div id="box">ready</div>
    <script>
      window.addEventListener('DOMContentLoaded', () => {
        // Burst flood from JS -> C++
        for (let i = 0; i < 500; i++) {
          _native_call("ping", ["burst-" + i, String(i)]);
        }
        _native_call("run_suite", ["go"]);
      });
    </script>
  </body>
</html>
        )HTML");

        win.run();

        std::string last_err;
        if (win.last_error(last_err)) {
            std::cout << "[stress] final last_error: " << last_err << "\n";
        }
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        std::cout << "[stress] DONE in " << elapsed << " ms | total ping calls="
                  << native_calls.load() << " | bad=" << bad_payload_calls.load() << "\n";
    } catch (const webui::BridgeError& e) {
        std::cerr << "[FATAL BridgeError] " << e.what() << "\n";
        return 1;
    }
    return 0;
}
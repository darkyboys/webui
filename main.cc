#include "webui.hh"

#include <chrono>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string js_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out.push_back(static_cast<char>(c)); break;
        }
    }
    return out;
}

void push_log(webui::Window& win,
              std::string_view dir,
              std::string_view detail,
              double ms = -1.0) {
    std::string meta = ms >= 0.0
        ? (" (" + std::to_string(ms).substr(0, 5) + " ms)")
        : "";
    std::string line = js_escape(std::string(dir) + " " + std::string(detail) + meta);
    win.execute_js(
        "(() => {"
        "  const log = document.getElementById('log');"
        "  if (!log) return;"
        "  const row = document.createElement('div');"
        "  row.className = 'row " + std::string(dir == "JS->C++" ? "in" : "out") + "';"
        "  row.textContent = '" + line + "';"
        "  log.prepend(row);"
        "})();"
    );
}

} // namespace

int main() {
    try {
        webui::Window win("Bridge Wire Monitor", 760, 560, "bridge_cookies/cookies.db", 3000, true);
        int seq = 0;
        win.hide();

        // 1. JS -> C++ echo with round-trip timing back to JS
        win.create_function("send_msg", [&win, &seq](const std::vector<std::string>& args) {
            auto t0 = Clock::now();
            ++seq;
            std::string payload = args.empty() ? "" : args[0];

            std::cout << "[C++ <- JS #" << seq << "] " << payload << "\n";
            push_log(win, "JS->C++", "send_msg(#" + std::to_string(seq) + "): \"" + payload + "\"");

            // C++ -> JS: update reply box
            std::string reply = "C++ ack #" + std::to_string(seq) + " (" + std::to_string(payload.size()) + "B)";
            win.execute_js(
                "(() => {"
                "  const el = document.getElementById('cpp-reply');"
                "  if (el) el.textContent = '" + js_escape(reply) + "';"
                "})();"
            );

            // C++ -> JS (sync): read back DOM title to prove round-trip
            std::string doc_title = win.execute_js_and_get("document.title");
            double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            push_log(win, "C++->JS", "eval_sync(document.title) => \"" + doc_title + "\"", ms);
        });

        // 2. Burst test: 25 rapid JS -> C++ calls
        win.create_function("burst_ping", [&win, &seq](const std::vector<std::string>& args) {
            int n = args.empty() ? 1 : std::stoi(args[0]);
            ++seq;
            push_log(win, "JS->C++", "burst_ping #" + std::to_string(n) + " (seq=" + std::to_string(seq) + ")");
        });

        // 3. Deliberate error test to watch last_error + [webui] debug logs
        win.create_function("trigger_err", [&win](const std::vector<std::string>&) {
            push_log(win, "JS->C++", "trigger_err -> running bad JS");
            win.execute_js("(() => { throw new Error('demo boom'); })()");
            std::string err;
            if (win.last_error(err)) {
                win.execute_js(
                    "(() => {"
                    "  const el = document.getElementById('err-banner');"
                    "  if (el) el.textContent = 'last_error: " + js_escape(err) + "';"
                    "})();"
                );
            }
        });

        win.create_function("quit_app", [&win](const std::vector<std::string>&) {
            win.quit();
        });

        win.load_html(R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8" />
  <title>Bridge Wire Monitor</title>
  <style>
    body { font-family: ui-monospace, monospace; margin: 16px; background: #0d1017; color: #e6edf3; }
    .bar { display: flex; gap: 8px; margin-bottom: 10px; }
    input { flex: 1; padding: 8px 10px; background: #161b22; color: #fff; border: 1px solid #30363d; border-radius: 6px; }
    button { padding: 8px 12px; background: #238636; color: #fff; border: 0; border-radius: 6px; cursor: pointer; }
    button.alt { background: #1f6feb; }
    button.warn { background: #9e6a03; }
    button.stop { background: #da3633; }
    #cpp-reply { padding: 8px 10px; background: #161b22; border-left: 3px solid #58a6ff; margin-bottom: 8px; }
    #err-banner { color: #ffa657; font-size: 12px; min-height: 18px; margin-bottom: 8px; }
    #log { max-height: 360px; overflow: auto; border: 1px solid #30363d; border-radius: 6px; padding: 8px; background: #010409; }
    .row { padding: 4px 6px; border-bottom: 1px solid #161b22; font-size: 12px; }
    .row.in { color: #79c0ff; }
    .row.out { color: #7ee787; }
  </style>
</head>
<body>
  <div class="bar">
    <input id="msg" value="hello from JS" />
    <button onclick="sendMsg()">Send -> C++</button>
    <button class="alt" onclick="burst()">25x Burst</button>
    <button class="warn" onclick="triggerErr()">Test Error</button>
    <button class="stop" onclick="_native_call('quit_app', [])">Quit</button>
  </div>
  <div id="cpp-reply">Waiting for C++ ack...</div>
  <div id="err-banner"></div>
  <div id="log"></div>
  <script>
    function sendMsg() {
      const el = document.getElementById('msg');
      _native_call('send_msg', [el.value]);
    }
    function burst() {
      for (let i = 1; i <= 25; i++) {
        _native_call('burst_ping', [String(i)]);
      }
    }
    function triggerErr() {
      _native_call('trigger_err', []);
    }
  </script>
</body>
</html>
        )HTML");

        win.run();
        std::cout << "Bridge monitor closed cleanly.\n";
    } catch (const webui::BridgeError& e) {
        std::cerr << "WebUI error: " << e.what() << "\n";
        return 1;
    }
}
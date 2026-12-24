// SPDX-License-Identifier: MPL-2.0
#include "web.hpp"
#include <boost/asio/ip/address.hpp>
#include <charconv>
namespace arc::broker {
using namespace std::chrono_literals;
namespace {
constexpr int64_t lifetime = 7 * 86400;
std::string escape(View text) {
    std::string out;
    for (char c : text)
        switch (c) {
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '&':
            out += "&amp;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out += c;
        }
    return out;
}
std::string trim(View input) {
    auto start = input.find_first_not_of(" \t\r\n");
    if (start == input.npos)
        return {};
    return std::string(input.substr(start, input.find_last_not_of(" \t\r\n") - start + 1));
}
std::string decode(View value) {
    std::string result;
    for (size_t i = 0; i < value.size(); i++) {
        if (value[i] == '+')
            result += ' ';
        else if (value[i] != '%')
            result += value[i];
        else {
            unsigned byte;
            if (value.size() - i < 3)
                throw std::invalid_argument("bad form escape");
            auto begin = value.data() + i + 1;
            auto [p, ec] = std::from_chars(begin, begin + 2, byte, 16);
            if (ec != std::errc{} || p != begin + 2 || !byte)
                throw std::invalid_argument("bad form escape");
            result += char(byte);
            i += 2;
        }
    }
    return result;
}
std::map<std::string, std::string> fields(View data, char separator) {
    std::map<std::string, std::string> items;
    while (!data.empty()) {
        auto end = data.find(separator);
        auto pair = data.substr(0, end);
        auto eq = pair.find('=');
        if (eq != View::npos) {
            auto key = trim(pair.substr(0, eq));
            auto value = pair.substr(eq + 1);
            if (!items.emplace(key, separator == '&' ? decode(value) : std::string(value)).second)
                throw std::invalid_argument("duplicate form field");
        }
        if (end == View::npos)
            break;
        data.remove_prefix(end + 1);
    }
    return items;
}
Page page(View title, const std::string &content, unsigned status = 200) {
    return {
        status,
        std::string(
            R"html(<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>)html") +
            escape(title) +
            R"html( · DesktopArc</title><style>body{font:16px/1.5 system-ui;color:#172135;background:#f4f6fb;margin:0}main{max-width:38rem;margin:6vh auto;background:white;border:1px solid #d5dae4;padding:2rem;border-radius:16px}label,code{display:block;margin:1rem 0}button,input{font:inherit;border:1px solid #aeb8ca;border-radius:6px;padding:.55rem .8rem}input{display:block;width:100%;box-sizing:border-box}button{background:#183c84;color:white;cursor:pointer;margin:.25rem .25rem .25rem 0}a{color:#174889}section{border-top:1px solid #d5dae4;margin-top:1.5rem;padding:1rem 0}code{overflow-wrap:anywhere}nav{font-weight:bold;font-size:1.1rem}</style><main><nav><a href="/">DesktopArc</a></nav><h1>)html" +
            escape(title) + "</h1>" + content + "</main></html>",
        {},
        {}};
}
Page redirect(std::string path, std::string cookie = {}) {
    return {303, {}, std::move(path), std::move(cookie)};
}
std::string cookie(View token, int64_t age) {
    return "arc_session=" + std::string(token) + "; Path=/; Max-Age=" + std::to_string(age) +
           "; Secure; HttpOnly; SameSite=Lax";
}
std::string fingerprint(const std::string &encoded) {
    return identity::PublicKey::parse(encoded).fingerprint().groups();
}
} // namespace
std::string Web::address(const WebRequest &request) const {
    if (std::ranges::find(config.proxies, request.peer) == config.proxies.end())
        return request.peer;
    auto last = request.forwarded.rfind(',');
    auto value = trim(View(request.forwarded).substr(last == View::npos ? 0 : last + 1));
    boost::system::error_code ec;
    auto ip = boost::asio::ip::make_address(value, ec);
    return ec ? request.peer : ip.to_string();
}
Page Web::request(const WebRequest &request, Timestamp now) {
    auto post = request.method == "POST";
    auto end = request.target.find('?');
    auto path = request.target.substr(0, end);
    auto params = fields(post                ? View(request.form)
                         : end == View::npos ? View{}
                                             : View(request.target).substr(end + 1),
                         '&');
    auto token = fields(request.cookies, ';')["arc_session"];
    auto missing = []() { return page("Page unavailable", "<p>Check the address and try again.</p>", 404); };
    if (!post && request.method != "GET")
        return missing();
    if (path == "/login") {
        auto next = local_path(params["next"]);
        auto form = [&](unsigned status, std::string reason) {
            std::string body =
                "<p>" + reason + "</p><form method=post action=/login><input type=hidden name=next value=\"" +
                escape(next) +
                "\">"
                "<label>Email<input type=email name=email autocomplete=username required></label>"
                "<label>Password<input type=password name=password autocomplete=current-password "
                "required></label>"
                "<button>Sign in</button></form>";
            if (config.registration)
                body += "<p><a href=/register>Create account</a></p>";
            return page("Sign in", body, status);
        };
        if (!post)
            return form(200, "");
        auto email = trim(params["email"]);
        for (char &c : email)
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
        const auto time = now.monotonic;
        std::erase_if(attempts, [&](auto &p) {
            auto &a = p.second;
            return a.until <= time && (a.failures.empty() || time - a.failures.back() > 15min);
        });
        std::array keys{"ip/" + address(request), "email/" + email};
        for (auto &key : keys)
            if (auto it = attempts.find(key); it != attempts.end() && it->second.until > time)
                return form(429, "Too many unsuccessful attempts. Try again in a few minutes.");
        auto account = store.verify(email, params["password"]);
        if (!account) {
            for (auto &key : keys) {
                auto &a = attempts[key];
                while (!a.failures.empty() && time - a.failures.front() > 15min)
                    a.failures.pop_front();
                a.failures.push_back(time);
                if (a.failures.size() >= 5) {
                    a.until = time + 5min;
                    a.failures.clear();
                }
            }
            return form(401, "Check your email and password.");
        }
        attempts.erase(keys[1]);
        store.logout(token);
        return redirect(next, cookie(store.login(account->id, now.unix_seconds + lifetime), lifetime));
    }
    if (path == "/register" && config.registration) {
        if (!post)
            return page(
                "Create account",
                "<form method=post action=/register><label>Name<input name=display_name required></label>"
                "<label>Email<input type=email name=email required></label><label>Password<input "
                "type=password name=password minlength=10 required></label>"
                "<button>Create account</button></form>");
        auto name = trim(params["display_name"]), email = trim(params["email"]);
        auto &password = params["password"];
        if (name.empty() || email.find('@') == email.npos ||
            std::ranges::count_if(password, [](unsigned char c) { return (c & 0xc0) != 0x80; }) < 10)
            return page("Check your details",
                        "Enter a name, email and a password of at least ten characters.", 400);
        if (!store.add_account(email, name, password, now.unix_seconds))
            return page("Account already exists", "<a href=/login>Sign in</a>", 409);
        return redirect("/login");
    }
    if (path == "/logout" && post) {
        store.logout(token);
        return redirect("/login", cookie("", 0));
    }
    if (path != "/" && path != "/device" && path != "/devices/remove" && path != "/tokens")
        return missing();
    auto owner = store.session(token, now.unix_seconds);
    auto code = normalize(params["code"]);
    if (!owner)
        return redirect(path == "/device" ? "/login?next=%2Fdevice%3Fcode%3D" + code : "/login");
    if (path == "/" && !post) {
        auto account = store.account(*owner);
        auto body = "<p>" + escape(account.email) + "</p><p><a href=/device>Add a device</a></p>";
        for (auto &device : store.devices(*owner)) {
            body +=
                "<section><strong>" + escape(device.name) + "</strong> · " + escape(device.platform) + " · " +
                escape(device.role) + "<code>" + fingerprint(device.key) +
                "</code><form action=/devices/remove method=post><input type=hidden name=device_id value=\"" +
                escape(device.id) + "\"><button>Remove device</button></form></section>";
        }
        body += "<section><form method=post action=/tokens><button>Create enrollment token</button></form>"
                "<form method=post action=/logout><button>Sign out</button></form></section>";
        return page(account.name, body);
    }
    if (path == "/device") {
        if (post) {
            auto decision = params["decision"];
            if (decision != "approve" && decision != "decline")
                throw std::invalid_argument("bad decision");
            if (!store.decide(code, *owner, decision == "approve", now.unix_seconds))
                return page("Code expired", "Restart enrollment on the device.");
            return decision == "approve"
                       ? page("Device approved", "The device will finish signing in automatically.")
                       : page("Device declined", "This device has no access to the account.");
        }
        if (code.empty())
            return page("Add a device", "<form action=/device><label>Device code<input name=code "
                                        "required></label><button>Continue</button></form>");
        auto device = store.pending(code, now.unix_seconds);
        if (!device)
            return page("Code unavailable", "Start again on the device.", 404);
        auto text = [&](auto key) { return escape(device->at(key).template get<std::string>()); };
        return page("Approve this device?",
                    "<p>" + text("name") + " · " + text("role") + " · " + text("platform") +
                        "</p><p>Compare the fingerprint with the one on your device.</p><code>" +
                        fingerprint(device->at("key").get<std::string>()) +
                        "</code><form action=/device method=post><input type=hidden name=code value=\"" +
                        code +
                        "\"><button name=decision value=approve>Approve</button><button name=decision "
                        "value=decline>Decline</button></form>");
    }
    if (path == "/tokens" && post) {
        auto expires = now.unix_seconds + 86400;
        auto token = store.token(*owner, expires);
        return page("Enrollment token", "<p>Use this token once before " + format_time(expires) +
                                            ".</p><code>" + token + "</code>");
    }
    if (path == "/devices/remove" && post) {
        auto device = store.device(params["device_id"]);
        if (device && device->owner == *owner)
            store.remove(device->id, true);
        return redirect("/");
    }
    return missing();
}
} // namespace arc::broker

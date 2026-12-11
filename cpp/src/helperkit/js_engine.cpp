// JavaScriptCore wrapper for the interpreter and custom_tool helpers. No Python reference: this replaces the Python
// `exec` of cpp/helpers/interpreter.py and cpp/helpers/custom_tool.py with the system JavaScript engine.
#include "js_engine.hpp"

#include <JavaScriptCore/JavaScript.h>

#include <span>
#include <utility>

namespace astrala::helperkit::js {

namespace {

// ---- UTF-8 <-> UTF-16 (invalid input becomes U+FFFD; lone surrogates too). Strings may hold NUL bytes.
std::u16string to_utf16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        char32_t cp = 0xFFFD;
        std::size_t n = 1;
        auto cont = [&](std::size_t k) { return i + k < s.size() && (static_cast<unsigned char>(s[i + k]) & 0xC0U) == 0x80U; };
        auto cb = [&](std::size_t k) { return static_cast<char32_t>(static_cast<unsigned char>(s[i + k]) & 0x3FU); };
        if (b0 < 0x80) {
            cp = b0;
        } else if (b0 >= 0xC2 && b0 <= 0xDF && cont(1)) {
            cp = (static_cast<char32_t>(b0 & 0x1FU) << 6) | cb(1);
            n = 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF && cont(1) && cont(2)) {
            const char32_t v = (static_cast<char32_t>(b0 & 0x0FU) << 12) | (cb(1) << 6) | cb(2);
            if (v >= 0x800 && (v < 0xD800 || v > 0xDFFF)) {
                cp = v;
                n = 3;
            }
        } else if (b0 >= 0xF0 && b0 <= 0xF4 && cont(1) && cont(2) && cont(3)) {
            const char32_t v = (static_cast<char32_t>(b0 & 0x07U) << 18) | (cb(1) << 12) | (cb(2) << 6) | cb(3);
            if (v >= 0x10000 && v <= 0x10FFFF) {
                cp = v;
                n = 4;
            }
        }
        if (cp >= 0x10000) {
            const char32_t v = cp - 0x10000;
            out.push_back(static_cast<char16_t>(0xD800U + (v >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00U + (v & 0x3FFU)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += n;
    }
    return out;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

std::string from_utf16(std::span<const JSChar> s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char32_t u = s[i];
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            append_utf8(out, 0x10000 + ((u - 0xD800) << 10) + (static_cast<char32_t>(s[i + 1]) - 0xDC00));
            ++i;
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            append_utf8(out, 0xFFFD);
        } else {
            append_utf8(out, u);
        }
    }
    return out;
}

// Owns one JSStringRef.
class Str {
public:
    explicit Str(std::string_view utf8) {
        const std::u16string u = to_utf16(utf8);
        // C API boundary: JSChar is unsigned short; char16_t has the same size and representation.
        static_assert(sizeof(JSChar) == sizeof(char16_t));
        std::vector<JSChar> chars(u.begin(), u.end());
        ref_ = JSStringCreateWithCharacters(chars.data(), chars.size());
    }
    explicit Str(JSStringRef adopt) noexcept : ref_(adopt) {}
    Str(const Str&) = delete;
    Str& operator=(const Str&) = delete;
    ~Str() {
        if (ref_ != nullptr) JSStringRelease(ref_);
    }
    [[nodiscard]] JSStringRef get() const noexcept { return ref_; }
    [[nodiscard]] std::string utf8() const {
        if (ref_ == nullptr) return {};
        return from_utf16(std::span<const JSChar>(JSStringGetCharactersPtr(ref_), JSStringGetLength(ref_)));
    }

private:
    JSStringRef ref_ = nullptr;
};

constexpr std::string_view kPrelude = R"JS((function () {
  const out = globalThis.__astrala_out, err = globalThis.__astrala_err;
  delete globalThis.__astrala_out; delete globalThis.__astrala_err;
  const show = (v) => {
    try {
      if (typeof v === 'string') return v;
      if (v instanceof Error) return v.stack ? String(v) + '\n' + v.stack : String(v);
      if (typeof v === 'object' && v !== null) { const s = JSON.stringify(v); if (s !== undefined) return s; }
      return String(v);
    } catch (e) { return '[unprintable value]'; }
  };
  const line = (args) => Array.prototype.map.call(args, show).join(' ');
  const c = { log(...a) { out(line(a)); }, info(...a) { out(line(a)); }, debug(...a) { out(line(a)); },
              warn(...a) { err(line(a)); }, error(...a) { err(line(a)); } };
  Object.defineProperty(globalThis, 'console', { value: Object.freeze(c), writable: false, configurable: false });
  globalThis.print = c.log;
  const display = (v) => {
    try {
      if (typeof v === 'string') return JSON.stringify(v);
      if (typeof v === 'object' && v !== null && !(v instanceof Error)) {
        const s = JSON.stringify(v, null, 2); if (s !== undefined) return s;
      }
      return String(v);
    } catch (e) { return '[unprintable value]'; }
  };
  const settle = (v) => {
    if (v !== null && (typeof v === 'object' || typeof v === 'function') && typeof v.then === 'function') {
      const box = { state: 'pending' };
      Promise.resolve(v).then((x) => { box.state = 'ok'; box.value = x; }, (e) => { box.state = 'err'; box.error = e; });
      return box;
    }
    return { state: 'ok', value: v };
  };
  return { display, settle };
})())JS";

}   // namespace

struct Engine::Impl {
    JSGlobalContextRef ctx = nullptr;
    JSClassRef native_class = nullptr;
    JSObjectRef display = nullptr;   // protected
    JSObjectRef settle = nullptr;    // protected
    // Boxed: a bare std::function returning std::expected in a std container trips libc++ ADL (see helper.hpp).
    struct Box {
        Native fn;
    };
    std::vector<std::unique_ptr<Box>> natives;   // owned here; referenced by the function objects
    Sink out, err;

    [[nodiscard]] std::string to_string(JSValueRef v) const {
        JSValueRef exc = nullptr;
        JSStringRef s = JSValueToStringCopy(ctx, v, &exc);
        if (s == nullptr || exc != nullptr) {
            if (s != nullptr) JSStringRelease(s);
            return "[unprintable value]";
        }
        return Str(s).utf8();
    }
    [[nodiscard]] JSValueRef get(JSObjectRef o, std::string_view name) const {
        Str n(name);
        return JSObjectGetProperty(ctx, o, n.get(), nullptr);
    }
    [[nodiscard]] std::optional<Json> to_json(JSValueRef v, bool& faithful) const {
        faithful = false;
        if (JSValueIsUndefined(ctx, v)) return Json();
        JSValueRef exc = nullptr;
        JSStringRef s = JSValueCreateJSONString(ctx, v, 0, &exc);
        if (s == nullptr || exc != nullptr) {
            if (s != nullptr) JSStringRelease(s);
            return std::nullopt;
        }
        auto parsed = Json::parse(Str(s).utf8());
        if (!parsed) return std::nullopt;
        faithful = true;
        return std::move(*parsed);
    }
    [[nodiscard]] JSValueRef from_json(const Json& j) const {
        if (j.is_null()) return JSValueMakeNull(ctx);
        Str s(j.dump());
        JSValueRef v = JSValueMakeFromJSONString(ctx, s.get());
        return v != nullptr ? v : JSValueMakeNull(ctx);
    }
    void fill_error(Outcome& o, JSValueRef exc) const {
        o.ok = false;
        o.error = to_string(exc);
        if (JSValueIsObject(ctx, exc)) {
            JSObjectRef e = JSValueToObject(ctx, exc, nullptr);
            if (e != nullptr) {
                JSValueRef st = get(e, "stack");
                if (JSValueIsString(ctx, st)) o.stack = to_string(st);
                JSValueRef ln = get(e, "line");
                if (JSValueIsNumber(ctx, ln)) {
                    const double d = JSValueToNumber(ctx, ln, nullptr);
                    if (d >= 0 && d < 1e12) o.line = static_cast<long long>(d);
                }
            }
        }
    }
    void fill_value(Outcome& o, JSValueRef v) const {
        o.ok = true;
        o.undefined = JSValueIsUndefined(ctx, v);
        if (o.undefined) return;
        bool faithful = false;
        if (auto j = to_json(v, faithful)) o.value = std::move(*j);
        o.json_ok = faithful;
        JSValueRef exc = nullptr;
        JSValueRef shown = JSObjectCallAsFunction(ctx, display, nullptr, 1, &v, &exc);
        o.display = exc == nullptr ? to_string(shown) : std::string("[unprintable value]");
    }
};

namespace {
JSValueRef call_native(JSContextRef ctx, JSObjectRef function, JSObjectRef, size_t argc, const JSValueRef argv[],
                       JSValueRef* exception) {
    // C API boundary: the private pointer was set by Engine::define to a Native owned by the Engine.
    auto* box = static_cast<Engine::Impl::Box*>(JSObjectGetPrivate(function));
    Engine::Native* fn = box == nullptr ? nullptr : &box->fn;
    if (fn == nullptr) return JSValueMakeUndefined(ctx);
    std::vector<Json> args;
    const std::span<const JSValueRef> in(argv, argc);   // C API boundary
    for (std::size_t i = 0; i < in.size() && i < kMaxNativeArgs; ++i) {
        JSValueRef v = in[i];
        if (JSValueIsString(ctx, v)) {
            JSStringRef s = JSValueToStringCopy(ctx, v, nullptr);
            args.emplace_back(Str(s).utf8());
            continue;
        }
        JSValueRef exc = nullptr;
        JSStringRef s = JSValueIsUndefined(ctx, v) ? nullptr : JSValueCreateJSONString(ctx, v, 0, &exc);
        if (s == nullptr) {
            args.emplace_back();
            continue;
        }
        auto parsed = Json::parse(Str(s).utf8());
        args.push_back(parsed ? std::move(*parsed) : Json());
    }
    auto r = (*fn)(args);
    if (!r) {
        Str msg(r.error().message);
        JSValueRef m = JSValueMakeString(ctx, msg.get());
        *exception = JSObjectMakeError(ctx, 1, &m, nullptr);
        return JSValueMakeUndefined(ctx);
    }
    if (r->is_null()) return JSValueMakeNull(ctx);
    Str s(r->dump());
    JSValueRef v = JSValueMakeFromJSONString(ctx, s.get());
    return v != nullptr ? v : JSValueMakeNull(ctx);
}
}   // namespace

Engine::Engine(Sink out, Sink err) : impl_(std::make_unique<Impl>()) {
    impl_->out = std::move(out);
    impl_->err = std::move(err);
    impl_->ctx = JSGlobalContextCreate(nullptr);
    JSClassDefinition def = kJSClassDefinitionEmpty;
    def.className = "AstralaNative";
    def.callAsFunction = call_native;
    impl_->native_class = JSClassCreate(&def);
    define("", "__astrala_out", [this](const std::vector<Json>& a) -> Result<Json> {
        if (impl_->out) impl_->out(a.empty() ? std::string_view() : std::string_view(a[0].str()));
        return Json();
    });
    define("", "__astrala_err", [this](const std::vector<Json>& a) -> Result<Json> {
        if (impl_->err) impl_->err(a.empty() ? std::string_view() : std::string_view(a[0].str()));
        return Json();
    });
    Str src(kPrelude);
    JSValueRef exc = nullptr;
    JSValueRef tools = JSEvaluateScript(impl_->ctx, src.get(), nullptr, nullptr, 1, &exc);
    if (exc == nullptr && JSValueIsObject(impl_->ctx, tools)) {
        JSObjectRef t = JSValueToObject(impl_->ctx, tools, nullptr);
        auto pick = [&](std::string_view n) -> JSObjectRef {
            JSValueRef v = impl_->get(t, n);
            if (!JSValueIsObject(impl_->ctx, v)) return nullptr;
            JSObjectRef o = JSValueToObject(impl_->ctx, v, nullptr);
            JSValueProtect(impl_->ctx, o);
            return o;
        };
        impl_->display = pick("display");
        impl_->settle = pick("settle");
    }
}

Engine::~Engine() {
    if (impl_->display != nullptr) JSValueUnprotect(impl_->ctx, impl_->display);
    if (impl_->settle != nullptr) JSValueUnprotect(impl_->ctx, impl_->settle);
    JSGlobalContextRelease(impl_->ctx);
    JSClassRelease(impl_->native_class);
}

void Engine::define(std::string_view object, std::string_view name, Native fn) {
    impl_->natives.push_back(std::make_unique<Impl::Box>(Impl::Box{std::move(fn)}));
    JSContextRef ctx = impl_->ctx;
    JSObjectRef target = JSContextGetGlobalObject(ctx);
    if (!object.empty()) {
        JSValueRef existing = impl_->get(target, object);
        JSObjectRef o = JSValueIsObject(ctx, existing) ? JSValueToObject(ctx, existing, nullptr) : nullptr;
        if (o == nullptr) {
            o = JSObjectMake(ctx, nullptr, nullptr);
            Str on(object);
            JSObjectSetProperty(ctx, target, on.get(), o, kJSPropertyAttributeNone, nullptr);
        }
        target = o;
    }
    JSObjectRef f = JSObjectMake(ctx, impl_->native_class, impl_->natives.back().get());
    Str n(name);
    JSObjectSetProperty(ctx, target, n.get(), f, kJSPropertyAttributeDontEnum, nullptr);
}

Outcome Engine::eval(std::string_view code, std::string_view source_url) {
    Outcome o;
    Str src(code), url(source_url);
    JSValueRef exc = nullptr;
    JSValueRef v = JSEvaluateScript(impl_->ctx, src.get(), nullptr, url.get(), 1, &exc);
    if (exc != nullptr) impl_->fill_error(o, exc);
    else impl_->fill_value(o, v);
    return o;
}

bool Engine::has_function(std::string_view name) {
    JSContextRef ctx = impl_->ctx;
    JSValueRef v = impl_->get(JSContextGetGlobalObject(ctx), name);
    if (!JSValueIsObject(ctx, v)) return false;
    JSObjectRef o = JSValueToObject(ctx, v, nullptr);
    return o != nullptr && JSObjectIsFunction(ctx, o);
}

Outcome Engine::call(std::string_view name, const Json& arg) {
    Outcome o;
    JSContextRef ctx = impl_->ctx;
    if (!has_function(name)) {
        o.error = std::string("TypeError: ").append(name).append(" is not a function");
        return o;
    }
    JSObjectRef fn = JSValueToObject(ctx, impl_->get(JSContextGetGlobalObject(ctx), name), nullptr);
    JSValueRef a = impl_->from_json(arg);
    JSValueRef exc = nullptr;
    JSValueRef v = JSObjectCallAsFunction(ctx, fn, nullptr, 1, &a, &exc);
    if (exc != nullptr) {
        impl_->fill_error(o, exc);
        return o;
    }
    if (impl_->settle == nullptr) {
        impl_->fill_value(o, v);
        return o;
    }
    // A promise is settled by the microtask queue, which JavaScriptCore runs when this outermost call returns.
    JSValueRef box_v = JSObjectCallAsFunction(ctx, impl_->settle, nullptr, 1, &v, &exc);
    if (exc != nullptr || !JSValueIsObject(ctx, box_v)) {
        impl_->fill_value(o, v);
        return o;
    }
    JSObjectRef box = JSValueToObject(ctx, box_v, nullptr);
    const std::string state = impl_->to_string(impl_->get(box, "state"));
    if (state == "ok") impl_->fill_value(o, impl_->get(box, "value"));
    else if (state == "err") impl_->fill_error(o, impl_->get(box, "error"));
    else o.error = "Error: the promise returned by the tool never settled (there are no timers in this runtime)";
    return o;
}

std::optional<SyntaxProblem> Engine::check_syntax(std::string_view code, std::string_view source_url) {
    Str src(code), url(source_url);
    JSValueRef exc = nullptr;
    if (JSCheckScriptSyntax(impl_->ctx, src.get(), url.get(), 1, &exc)) return std::nullopt;
    Outcome o;
    if (exc != nullptr) impl_->fill_error(o, exc);
    SyntaxProblem p;
    p.line = o.line;
    p.message = o.error.empty() ? std::string("SyntaxError") : o.error;
    return p;
}

}   // namespace astrala::helperkit::js

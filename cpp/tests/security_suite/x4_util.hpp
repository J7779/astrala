// X4 (security test ports test_round5_supply / test_round5_web): small helpers the two files share.
// - RoDb: Python's sqlite3.connect(f"file:{path}?mode=ro", uri=True) on the macOS system SQLite, loaded at run time
//   (dlopen /usr/lib/libsqlite3.dylib on macOS, libsqlite3.so.0 elsewhere), so the conformance executable needs no extra link library.
// - lower, has, until (the web file's until(): AssertionError after the timeout).
#pragma once

#if ASTRALA_WINDOWS
// Windows: LoadLibrary/GetProcAddress (the SQLite DLL the build links). <windows.h> comes before the app headers of the
// including test, so the access-right macro DELETE that would clash with them is removed again.
#include <windows.h>
#undef DELETE
#else
#include <dlfcn.h>
#endif
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "kit/kit.hpp"

namespace x4 {

using astrala::Json;
using namespace astrala::kit;

struct Sqlite {
    decltype(&sqlite3_open_v2) open_v2 = nullptr;
    decltype(&sqlite3_close_v2) close_v2 = nullptr;
    decltype(&sqlite3_busy_timeout) busy_timeout = nullptr;
    decltype(&sqlite3_prepare_v2) prepare_v2 = nullptr;
    decltype(&sqlite3_bind_text) bind_text = nullptr;
    decltype(&sqlite3_step) step = nullptr;
    decltype(&sqlite3_finalize) finalize = nullptr;
    decltype(&sqlite3_column_count) column_count = nullptr;
    decltype(&sqlite3_column_type) column_type = nullptr;
    decltype(&sqlite3_column_int64) column_int64 = nullptr;
    decltype(&sqlite3_column_double) column_double = nullptr;
    decltype(&sqlite3_column_text) column_text = nullptr;
    decltype(&sqlite3_column_bytes) column_bytes = nullptr;
    decltype(&sqlite3_errmsg) errmsg = nullptr;

    static const Sqlite& get() {
        static const Sqlite api = [] {
            Sqlite a;
#if ASTRALA_MACOS
            void* h = ::dlopen("/usr/lib/libsqlite3.dylib", RTLD_NOW | RTLD_LOCAL);
#elif ASTRALA_WINDOWS
            HMODULE h = ::LoadLibraryExW(L"libsqlite3-0.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (h == nullptr) h = ::LoadLibraryExW(L"sqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
            void* h = ::dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
#endif
            if (h == nullptr) throw std::runtime_error("cannot load the system SQLite");
#if ASTRALA_WINDOWS
            auto sym = [h](auto& fn, const char* name) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(::GetProcAddress(h, name)));
#else
            auto sym = [h](auto& fn, const char* name) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(::dlsym(h, name));
#endif
                if (fn == nullptr) throw std::runtime_error(std::string("system SQLite lacks ") + name);
            };
            sym(a.open_v2, "sqlite3_open_v2");
            sym(a.close_v2, "sqlite3_close_v2");
            sym(a.busy_timeout, "sqlite3_busy_timeout");
            sym(a.prepare_v2, "sqlite3_prepare_v2");
            sym(a.bind_text, "sqlite3_bind_text");
            sym(a.step, "sqlite3_step");
            sym(a.finalize, "sqlite3_finalize");
            sym(a.column_count, "sqlite3_column_count");
            sym(a.column_type, "sqlite3_column_type");
            sym(a.column_int64, "sqlite3_column_int64");
            sym(a.column_double, "sqlite3_column_double");
            sym(a.column_text, "sqlite3_column_text");
            sym(a.column_bytes, "sqlite3_column_bytes");
            sym(a.errmsg, "sqlite3_errmsg");
            return a;
        }();
        return api;
    }
};

// A read-only connection (file:...?mode=ro). Rows come back as JSON arrays of column values (Python tuples).
class RoDb {
public:
    explicit RoDb(const std::filesystem::path& path) : api_(Sqlite::get()) {
        const std::string uri = "file:" + path.string() + "?mode=ro";
        if (api_.open_v2(uri.c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
            const std::string err = db_ != nullptr ? api_.errmsg(db_) : "out of memory";
            if (db_ != nullptr) api_.close_v2(db_);
            throw std::runtime_error("sqlite3.connect " + uri + ": " + err);
        }
        api_.busy_timeout(db_, 5000);
    }
    RoDb(const RoDb&) = delete;
    RoDb& operator=(const RoDb&) = delete;
    ~RoDb() { api_.close_v2(db_); }

    // c.execute(sql, params).fetchall(); text parameters only (every query here binds ids).
    std::vector<Json> rows(const std::string& sql, const std::vector<std::string>& params = {}) {
        sqlite3_stmt* st = nullptr;
        if (api_.prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
            throw std::runtime_error("sqlite: " + std::string(api_.errmsg(db_)) + " in " + sql);
        for (std::size_t i = 0; i < params.size(); ++i)
            api_.bind_text(st, static_cast<int>(i + 1), params[i].c_str(), static_cast<int>(params[i].size()),
                           SQLITE_TRANSIENT);
        std::vector<Json> out;
        for (;;) {
            const int rc = api_.step(st);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) {
                const std::string err = api_.errmsg(db_);
                api_.finalize(st);
                throw std::runtime_error("sqlite: " + err + " in " + sql);
            }
            Json row = Json::array();
            for (int c = 0; c < api_.column_count(st); ++c) {
                switch (api_.column_type(st, c)) {
                    case SQLITE_NULL: row.push_back(Json()); break;
                    case SQLITE_INTEGER: row.push_back(Json(static_cast<std::int64_t>(api_.column_int64(st, c)))); break;
                    case SQLITE_FLOAT: row.push_back(Json(api_.column_double(st, c))); break;
                    default: {
                        const auto* t = reinterpret_cast<const char*>(api_.column_text(st, c));
                        row.push_back(Json(std::string(t != nullptr ? t : "", static_cast<std::size_t>(api_.column_bytes(st, c)))));
                    }
                }
            }
            out.push_back(std::move(row));
        }
        api_.finalize(st);
        return out;
    }
    // c.execute(sql, params).fetchone()[0]
    Json scalar(const std::string& sql, const std::vector<std::string>& params = {}) {
        auto r = rows(sql, params);
        if (r.empty()) throw std::runtime_error("TypeError: fetchone() returned None for " + sql);
        return r.front()[std::size_t{0}];
    }

private:
    const Sqlite& api_;
    sqlite3* db_ = nullptr;
};

inline std::string lower(std::string_view s) {
    std::string o(s);
    std::ranges::transform(o, o.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return o;
}
inline bool has(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

// Python [x[key] for x in list] as strings.
inline std::vector<std::string> strs_of(const Json& list, std::string_view key) {
    std::vector<std::string> out;
    for (const auto& x : list.items()) out.push_back(x[key].str());
    return out;
}

}   // namespace x4

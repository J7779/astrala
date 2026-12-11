// X2 (security test ports): Python's sqlite3 module as the tests use it, on the macOS system SQLite loaded at run
// time (dlopen /usr/lib/libsqlite3.dylib on macOS, libsqlite3.so.0 elsewhere), so a conformance executable needs no extra link library.
//
//   x2::Db db(sm.data / "astrala.db");                         // sqlite3.connect(path, timeout=10)
//   db.exec("DELETE FROM replies WHERE user_id=?", {uid});     // con.execute(...); con.commit() (autocommit)
//   db.rows("SELECT * FROM users WHERE email=?", {email})      // [dict(r) for r in ...] as JSON objects
//   db.scalar("SELECT COUNT(*) FROM replies WHERE user_id=?", {uid}).int_or(-1)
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

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "kit/json.hpp"

namespace x2 {

using astrala::Json;

struct SqliteApi {
    decltype(&sqlite3_open_v2) open_v2 = nullptr;
    decltype(&sqlite3_close_v2) close_v2 = nullptr;
    decltype(&sqlite3_busy_timeout) busy_timeout = nullptr;
    decltype(&sqlite3_prepare_v2) prepare_v2 = nullptr;
    decltype(&sqlite3_bind_text) bind_text = nullptr;
    decltype(&sqlite3_bind_int64) bind_int64 = nullptr;
    decltype(&sqlite3_bind_double) bind_double = nullptr;
    decltype(&sqlite3_bind_null) bind_null = nullptr;
    decltype(&sqlite3_step) step = nullptr;
    decltype(&sqlite3_finalize) finalize = nullptr;
    decltype(&sqlite3_column_count) column_count = nullptr;
    decltype(&sqlite3_column_name) column_name = nullptr;
    decltype(&sqlite3_column_type) column_type = nullptr;
    decltype(&sqlite3_column_int64) column_int64 = nullptr;
    decltype(&sqlite3_column_double) column_double = nullptr;
    decltype(&sqlite3_column_text) column_text = nullptr;
    decltype(&sqlite3_column_bytes) column_bytes = nullptr;
    decltype(&sqlite3_errmsg) errmsg = nullptr;

    static const SqliteApi& get() {
        static const SqliteApi api = [] {
            SqliteApi a;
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
                if (fn == nullptr) throw std::runtime_error(std::string("SQLite symbol missing: ") + name);
            };
            sym(a.open_v2, "sqlite3_open_v2");
            sym(a.close_v2, "sqlite3_close_v2");
            sym(a.busy_timeout, "sqlite3_busy_timeout");
            sym(a.prepare_v2, "sqlite3_prepare_v2");
            sym(a.bind_text, "sqlite3_bind_text");
            sym(a.bind_int64, "sqlite3_bind_int64");
            sym(a.bind_double, "sqlite3_bind_double");
            sym(a.bind_null, "sqlite3_bind_null");
            sym(a.step, "sqlite3_step");
            sym(a.finalize, "sqlite3_finalize");
            sym(a.column_count, "sqlite3_column_count");
            sym(a.column_name, "sqlite3_column_name");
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

class Db {
public:
    explicit Db(const std::filesystem::path& path, int timeout_ms = 10'000) : api_(SqliteApi::get()) {
#if ASTRALA_WINDOWS
        const std::u8string utf8 = path.u8string();   // SQLite file names are UTF-8
        if (api_.open_v2(reinterpret_cast<const char*>(utf8.c_str()), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
#else
        if (api_.open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
#endif
            const std::string err = db_ ? api_.errmsg(db_) : "out of memory";
            if (db_) api_.close_v2(db_);
            db_ = nullptr;
            throw std::runtime_error("sqlite open " + path.string() + ": " + err);
        }
        api_.busy_timeout(db_, timeout_ms);
    }
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;
    ~Db() {
        if (db_) api_.close_v2(db_);
    }

    // Runs one statement with positional parameters; returns the rows as JSON objects (column -> value).
    std::vector<Json> rows(const std::string& sql, const std::vector<Json>& params = {}) {
        sqlite3_stmt* st = nullptr;
        if (api_.prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) throw std::runtime_error("sqlite prepare: " + std::string(api_.errmsg(db_)));
        for (std::size_t i = 0; i < params.size(); ++i) {
            const int n = static_cast<int>(i + 1);
            const Json& p = params[i];
            if (p.is_null()) api_.bind_null(st, n);
            else if (p.is_int()) api_.bind_int64(st, n, p.int_or(0));
            else if (p.is_number()) api_.bind_double(st, n, p.double_or(0));
            else api_.bind_text(st, n, p.str().c_str(), static_cast<int>(p.str().size()), SQLITE_TRANSIENT);
        }
        std::vector<Json> out;
        for (;;) {
            const int rc = api_.step(st);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) {
                const std::string err = api_.errmsg(db_);
                api_.finalize(st);
                throw std::runtime_error("sqlite step: " + err);
            }
            Json row = Json::object();
            for (int c = 0; c < api_.column_count(st); ++c) {
                const char* name = api_.column_name(st, c);
                switch (api_.column_type(st, c)) {
                    case SQLITE_INTEGER: row.set(name, Json(static_cast<long long>(api_.column_int64(st, c)))); break;
                    case SQLITE_FLOAT: row.set(name, Json(api_.column_double(st, c))); break;
                    case SQLITE_NULL: row.set(name, Json()); break;
                    default: {
                        const auto* t = reinterpret_cast<const char*>(api_.column_text(st, c));
                        row.set(name, Json(std::string(t ? t : "", static_cast<std::size_t>(api_.column_bytes(st, c)))));
                    }
                }
            }
            out.push_back(std::move(row));
        }
        api_.finalize(st);
        return out;
    }
    void exec(const std::string& sql, const std::vector<Json>& params = {}) { (void)rows(sql, params); }
    // The first column of the first row (null when there is no row).
    Json scalar(const std::string& sql, const std::vector<Json>& params = {}) {
        auto r = rows(sql, params);
        if (r.empty() || r[0].members().empty()) return Json();
        return r[0].members()[0].second;
    }

private:
    const SqliteApi& api_;
    sqlite3* db_ = nullptr;
};

}   // namespace x2

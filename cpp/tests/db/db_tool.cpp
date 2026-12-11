// Test helper for the db library (not shipped): used by the crash test (a child killed mid-transaction), by
// tests/db/interop.zsh (C++ against the Python-made golden database).
//
//   db_tool fingerprint <db>             print schema_fingerprint()
//   db_tool apply-core <db>              apply the core schema; print "migrated=[..] user_version=N"
//   db_tool crash-in-transaction <db>    insert rows in an open transaction, then SIGKILL itself
//   db_tool write-sample <db>            write rows the Python side reads back
//   db_tool read-sample <db>             read rows the Python side wrote
//   db_tool integrity <db>               PRAGMA integrity_check of a file, read-only
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <csignal>
#endif
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/db/vectors.hpp"

using namespace astrala::db;

namespace {

int die(std::string_view what, const astrala::Error& e) {
    std::fputs(std::format("{}: {} {}\n", what, e.code, e.message).c_str(), stderr);
    return 1;
}

void out(std::string_view s) { std::fputs(std::string(s).c_str(), stdout); }

int run(std::string_view cmd, const std::string& path) {
    if (cmd == "integrity") {
        auto st = verify_file(path);
        if (!st) return die("integrity", st.error());
        out("ok\n");
        return 0;
    }
    auto db = Database::open(path, OpenOptions{.read_only = cmd == "fingerprint", .create = cmd != "fingerprint"});
    if (!db) return die("open", db.error());
    if (cmd == "fingerprint") {
        auto fp = schema_fingerprint(*db);
        if (!fp) return die("fingerprint", fp.error());
        out(*fp);
        return 0;
    }
    if (cmd == "apply-core") {
        auto r = apply_core_schema(*db);
        if (!r) return die("apply", r.error());
        std::string m;
        for (auto v : r->migrated) m += (m.empty() ? "" : ",") + std::to_string(v);
        out(std::format("migrated=[{}] user_version={}\n", m, r->user_version));
        return 0;
    }
    if (cmd == "crash-in-transaction") {
        if (!db->script("CREATE TABLE IF NOT EXISTS crash (id INTEGER PRIMARY KEY, v TEXT)")) return 1;
        if (!db->execute("INSERT INTO crash (v) VALUES ('committed')")) return 1;
        auto tx = db->transaction();
        if (!tx) return die("tx", tx.error());
        for (int i = 0; i < 5000; ++i) {
            if (!db->execute("INSERT INTO crash (v) VALUES (?)", {Value(std::string(200, 'x'))})) return 1;
        }
        std::fflush(stdout);
#if ASTRALA_WINDOWS
        ::TerminateProcess(::GetCurrentProcess(), 9);   // no COMMIT, no cleanup (the SIGKILL of POSIX)
#else
        std::raise(SIGKILL);   // no COMMIT, no cleanup
#endif
        return 2;
    }
    if (cmd == "write-sample") {
        if (auto st = db->kv_set_text("cpp.sample", "{\"from\":\"cpp\",\"n\":1}"); !st) return die("kv", st.error());
        auto id = db->insert("replies", {{"ts", Value(unix_now())}, {"user_id", Value("cpp-user")}, {"model", Value("cpp-model")},
                                         {"output_tokens", Value(7)}, {"prompt_tokens", Value(3)}});
        if (!id) return die("insert", id.error());
        const std::vector<float> emb{1.0f, 2.0f, 3.0f};
        auto c = db->insert("kb_chunks", {{"kb_id", Value("kb-cpp")}, {"source_id", Value("s")}, {"text", Value("chunk from C++ \xC3\xA9")},
                                          {"ord", Value(0)}, {"emb", floats_to_value(emb)}});
        if (!c) return die("insert", c.error());
        out("ok\n");
        return 0;
    }
    if (cmd == "read-sample") {
        auto s = db->one("SELECT title, user_id, transcript FROM sessions WHERE id='py-chat'");
        if (!s) return die("session", s.error());
        auto kv = db->kv_get_text("py.sample");
        if (!kv) return die("kv", kv.error());
        auto emb = db->one("SELECT emb FROM kb_chunks WHERE kb_id='kb-py'");
        if (!emb) return die("emb", emb.error());
        auto usage = db->one("SELECT COALESCE(SUM(tokens),0) t FROM usage_ledger WHERE user_id='cpp-user'");
        std::string floats;
        if (*emb) {
            auto f = floats_from_blob((**emb).get_blob("emb").value_or(std::span<const std::uint8_t>()));
            if (f) {
                for (float x : *f) floats += std::format("{}{}", floats.empty() ? "" : ",", x);
            }
        }
        out(std::format("title={}\nuser={}\nkv={}\nemb={}\nusage={}\n", *s ? (**s).text_or("title", "") : "<none>",
                        *s ? (**s).text_or("user_id", "") : "<none>", kv->value_or("<none>"), floats,
                        usage && *usage ? (**usage).int_or("t", -1) : -1));
        return 0;
    }
    std::fputs("unknown command\n", stderr);
    return 2;
}

}   // namespace

int main(int argc, char** argv) {
    const std::vector<std::string_view> args(argv, argv + argc);
    if (args.size() != 3) {
        std::fputs("usage: db_tool <command> <db>\n", stderr);
        return 2;
    }
    return run(args[1], std::string(args[2]));
}

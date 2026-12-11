// Data compatibility with the Python workspace engine, both ways. Runs only when ASTRALA_WS_COMPAT_DB names a
// database in the scratch folder that astrala/workspace.py has written (see docs/status/workspace.md for the
// command); it then reads the Python records and writes its own for the Python side to read back.
#include <cstdlib>

#include "astrala/db/database.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_workspace;

TEST(ws_compat_python_data_both_ways) {
    const char* path = std::getenv("ASTRALA_WS_COMPAT_DB");
    if (path == nullptr || std::string_view(path).find(".test-data/cpp-wp15") == std::string_view::npos) return;
    auto opened = db::Database::open(path);
    REQUIRE(opened.has_value());
    auto& db = *opened;
    // Python -> C++
    auto projects = list_projects(db, "owner");
    REQUIRE(projects.has_value() && projects->size() == 1);
    const Json p = (*projects)[0];
    CHECK_EQ(p["name"].str(), std::string("Py project"));
    CHECK_EQ(p["instructions"].str(), std::string("Ünïcode ✓"));
    CHECK(p["knowledge"].is_array());
    CHECK_EQ(*project_of_chat(db, "owner", "chatpy01"), p["id"].str());
    auto mem = list_memory(db, "owner", {}, {}, MemoryScope::all);
    REQUIRE(mem.has_value());
    CHECK_EQ(mem->size(), 2u);
    CHECK_EQ(list_memory(db, "owner", {}, "é", MemoryScope::all)->size(), 2u);   // one-character words are ignored, as Python
    CHECK_EQ(list_memory(db, "owner", {}, "personal é", MemoryScope::all)->size(), 1u);
    const Json prefs = get_prefs(db, "owner");
    CHECK(prefs["auto_memory"].bool_or(false) && prefs["digest_tokens"].int_or(0) == 300);
    CHECK_EQ(prefs["disabled_builtin_skills"][0].str(), std::string("code-review"));
    auto skills = list_skills(db, "owner", {});
    REQUIRE(skills.has_value() && skills->size() == 1);
    CHECK_EQ((*skills)[0]["name"].str(), std::string("py-skill"));
    CHECK((*skills)[0]["allowed_tools"].dump() == R"(["read_file"])");
    CHECK_EQ((*skills)[0]["body"].str(), std::string("Body ✓"));
    auto cmds = list_commands(db, "owner", {});
    REQUIRE(cmds.has_value() && cmds->size() == 1);
    CHECK((*cmds)[0]["arguments"].dump() == R"(["file"])");
    CHECK_EQ(expand((*cmds)[0]["body"].str(), "a.py", {"file"}), std::string("Check a.py"));
    const Json hooks = get_hooks(db);
    REQUIRE(hooks.size() == 1);
    CHECK_EQ(hooks[0]["timeout"].double_or(0), 2.5);
    CHECK_EQ(hooks[0]["matcher"].str(), std::string("write_*"));
    // C++ -> Python (read back by py_side.py read)
    auto f = clean_project(*Json::parse(R"({"name":"Cpp project","knowledge":[{"agent_id":"a1","kb_id":"k1"}]})"), false);
    auto cp = create_project(db, "cpp", *f);
    REQUIRE(cp.has_value());
    REQUIRE(update_project(db, "cpp", (*cp)["id"].str(), *Json::parse(R"({"knowledge":[{"agent_id":"a1","kb_id":"k1"}]})")).has_value());
    REQUIRE(attach_chat(db, "cpp", (*cp)["id"].str(), "chatcpp01").has_value());
    REQUIRE(add_memory(db, "cpp", Json("cpp fact ✓")).has_value());
    REQUIRE(add_memory(db, "cpp", Json("cpp project fact"), (*cp)["id"].str()).has_value());
    REQUIRE(set_prefs(db, "cpp", *Json::parse(R"({"memory_enabled":false,"digest_tokens":250})")).has_value());
    auto sk = parse_skill("---\nname: cpp-skill\ndescription: from c++\nallowed-tools: [list_files, read_file]\n---\nC++ body ✓");
    REQUIRE(sk.has_value());
    REQUIRE(save_skill(db, "cpp", *sk, {}, {}, false).has_value());
    auto c = clean_command(*Json::parse(R"({"name":"cppcmd","arguments":["path","mode"],"body":"Do $path in $mode"})"));
    REQUIRE(save_command(db, "cpp", *c).has_value());
    auto h = set_hooks(db, *Json::parse(R"([{"event":"post_tool","command":["/bin/echo","x"],"timeout":1}])"));
    REQUIRE(h.has_value());
}

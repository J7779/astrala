// Port of tests/integration/test_chatcore.py: chatcore against a real server (server mode, fake Ollama / LM Studio
// backends): request options arrive at the backend in its native shape, the sidebar routes work and are isolated
// per account, temporary chats store nothing.
#include "i2_common.hpp"

using namespace i2;

namespace {

const Json SCHEMA = J(R"({"name": "person", "schema": {"type": "object", "properties": {"name": {"type": "string"}}, "required": ["name"]}})");

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<World>("sm", [] {
               auto w = std::make_shared<World>();
               w->fakes = start_fakes();
               w->sm = std::make_unique<ServerMode>("chatcore-int", w->fakes.ports);
               w->sm->start();
               return w;
           }).sm;
}

std::vector<Json> chat_bodies(std::size_t n0, std::string_view kind) {
    const std::string path = kind == "ollama" ? "/api/chat" : "/v1/chat/completions";
    std::vector<Json> out;
    for (auto& b : fake::bodies_since(n0))
        if (b["kind"].str() == kind && b["path"].str() == path) out.push_back(b);
    return out;
}

Json hi() { return J(R"([{"role": "user", "content": "hi"}])"); }

}   // namespace

TEST(test_options_reach_ollama_natively) {
    auto& s = sm();
    auto n0 = fake::bodies_size();
    auto r = s.user_a->chat(hi(), obj({{"model", FAKE}, {"options", obj({{"seed", 11}, {"stop", arr({"END"})},
                                        {"response_format", obj({{"type", "json_schema"}, {"json_schema", SCHEMA}})}})}}));
    ASSERT_MSG(r.errors.empty(), join(r.errors));
    auto bodies = chat_bodies(n0, "ollama");
    REQUIRE(!bodies.empty());
    const Json body = bodies.back();
    REQUIRE(body["options"]["seed"] == Json(11) && body["options"]["stop"] == J(R"(["END"])"));
    REQUIRE(body["format"] == SCHEMA["schema"]);
    n0 = fake::bodies_size();
    (void)s.user_a->chat(hi(), obj({{"model", FAKE}, {"options", J(R"({"response_format": {"type": "json_object"}})")}}));
    bodies = chat_bodies(n0, "ollama");
    REQUIRE(!bodies.empty());
    REQUIRE(bodies.back()["format"] == Json("json"));
}

TEST(test_options_reach_lmstudio_openai_shape) {
    auto& s = sm();
    auto n0 = fake::bodies_size();
    const Json rf = obj({{"type", "json_schema"}, {"json_schema", SCHEMA}});
    auto r = s.user_a->chat(hi(), obj({{"model", FAKE_TAGS}, {"options", obj({{"seed", 5}, {"stop", arr({"###"})},
                                                                              {"response_format", rf}})}}));
    ASSERT_MSG(r.errors.empty(), join(r.errors));
    auto bodies = chat_bodies(n0, "lmstudio");
    REQUIRE(!bodies.empty());
    const Json body = bodies.back();
    REQUIRE(body["seed"] == Json(5) && body["stop"] == J(R"(["###"])"));
    REQUIRE(body["response_format"] == rf);
    n0 = fake::bodies_size();
    r = s.user_a->chat(hi(), obj({{"model", FAKE_TAGS},
                                  {"options", J(R"({"response_format": {"type": "json_object"}, "grammar": "root ::= x"})")}}));
    bodies = chat_bodies(n0, "lmstudio");
    REQUIRE(!bodies.empty());
    REQUIRE(bodies.back()["response_format"]["type"] == Json("json_schema"));   // LM Studio takes schemas only
    bool notice = false;
    for (const auto& n : r.events)
        if (n["type"].str() == "notice" && n["message"].str().find("grammar") != std::string::npos) notice = true;
    REQUIRE(notice);
}

TEST(test_temporary_chat_is_not_stored) {
    auto& s = sm();
    const auto sid = new_id("tmp");
    auto r = s.user_a->chat(J(R"([{"role": "user", "content": "secret temp"}])"),
                            obj({{"model", FAKE}, {"session_id", sid}, {"temporary", true}}));
    REQUIRE(!r.text.empty());
    REQUIRE(s.user_a->r("GET", "/api/chats/" + sid).status_code == 404);
}

TEST(test_cwd_refused_for_ordinary_user) {
    auto& s = sm();
    auto r = s.user_a->chat(hi(), obj({{"model", FAKE}, {"cwd", "/tmp"}}));
    REQUIRE(!r.errors.empty() && r.text.empty());
}

TEST(test_sidebar_routes_and_isolation) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    std::vector<std::string> cids;
    for (int i = 0; i < 3; ++i) cids.push_back(new_id("cc"));
    for (std::size_t i = 0; i < 3; ++i)
        (void)a.put("/api/chats/" + cids[i],
                    obj({{"title", std::format("chat {}", i)},
                         {"messages", arr({obj({{"role", "user"}, {"content", std::format("hello {}", i)}})})},
                         {"tree", obj({{"keep", static_cast<int>(i)}})}}));
    const Json before = a.get("/api/chats/" + cids[0])["updated"];
    const Json row = a.post("/api/chats/" + cids[0] + "/meta",
                            J(R"({"pinned": true, "folder": "Work", "tags": ["red", "blue"], "keep": true})"));
    REQUIRE(row["pinned"] == Json(true) && row["folder"] == Json("Work") && row["tags"] == J(R"(["red", "blue"])") &&
            row["keep"] == Json(true));
    (void)a.post("/api/chats/" + cids[1] + "/meta", J(R"({"archived": true, "tags": ["red"]})"));
    const Json got = a.get("/api/chats/" + cids[0]);
    REQUIRE(got["updated"] == before && got["tree"] == J(R"({"keep": 0})") && got["messages"][0]["content"] == Json("hello 0"));

    const Json lst = a.get("/api/chatlist");
    std::vector<std::string> mine;
    for (const auto& c : lst["chats"].items())
        if (has(cids, c["id"].str())) mine.push_back(c["id"].str());
    REQUIRE(!mine.empty() && mine[0] == cids[0]);                             // pinned first
    REQUIRE(std::set<std::string>(mine.begin(), mine.end()) == std::set<std::string>(cids.begin(), cids.end()));
    REQUIRE(has_keys(lst["chats"][0], {"pinned", "archived", "folder", "tags", "keep"}));
    REQUIRE(col(a.get("/api/chatlist?archived=1")["chats"]) == std::vector<std::string>{cids[1]});
    REQUIRE(!has(col(a.get("/api/chatlist?archived=0")["chats"]), cids[1]));
    {
        auto red = col(a.get("/api/chatlist?tag=red")["chats"]);
        REQUIRE(std::set<std::string>(red.begin(), red.end()) == (std::set<std::string>{cids[0], cids[1]}));
    }
    REQUIRE(col(a.get("/api/chatlist?folder=Work")["chats"]) == std::vector<std::string>{cids[0]});
    REQUIRE(a.get("/api/chatlist?q=hello%202")["total"] == Json(1));
    REQUIRE(has(col(a.get("/api/chats")["chats"]), cids[1]));                // the old list still returns everything
    const Json f = a.get("/api/chatlist/facets");
    REQUIRE(contains(f["folders"], J(R"({"name": "Work", "count": 1})")) && contains(f["tags"], J(R"({"name": "red", "count": 2})")));
    REQUIRE(f["archived"].int_or(0) >= 1 && f["pinned"].int_or(0) >= 1);

    // user B sees none of it and cannot change it
    for (const auto& id : col(b.get("/api/chatlist")["chats"])) REQUIRE(!has(cids, id));
    REQUIRE(b.get("/api/chatlist/facets")["folders"] == J("[]"));
    REQUIRE(b.r("POST", "/api/chats/" + cids[2] + "/meta", J(R"({"pinned": true})")).status_code == 404);
    {
        const Json c2 = a.get("/api/chats/" + cids[2]);
        const Json& p = c2["pinned"];
        REQUIRE(p.is_null() || p == Json(false));
    }
    const int st1 = s.anon->r("GET", "/api/chatlist").status_code;
    REQUIRE(st1 == 401 || st1 == 403);
    const int st2 = s.anon->r("POST", "/api/chats/" + cids[2] + "/meta", J(R"({"pinned": true})")).status_code;
    REQUIRE(st2 == 401 || st2 == 403);

    const Json ret = a.get("/api/retention");
    REQUIRE(ret["allowed"] == J("[7, 28, 90, 0]") && ret["days"] == Json(28) && ret["agents"].is_object());
    const int st3 = s.anon->r("GET", "/api/retention").status_code;
    REQUIRE(st3 == 401 || st3 == 403);
}

KIT_MAIN

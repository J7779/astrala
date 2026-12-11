// Json bridge. Python reference: astrala/db.py (kv_get / kv_set; rows as dicts serialised by the routes).
#include "astrala/db/json.hpp"

#include <format>

#include "astrala/db/database.hpp"

namespace astrala::db {

std::string repair_utf8(std::string_view s) {
    if (utf8_valid(s)) return std::string(s);
    std::string out;
    out.reserve(s.size() + 16);
    std::size_t i = 0;
    while (i < s.size()) {
        // Find the longest valid sequence starting at i (1..4 bytes).
        std::size_t len = 0;
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) len = 1;
        else if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) len = 3;
        else if (c >= 0xF0 && c <= 0xF4) len = 4;
        if (len > 0 && s.size() - i >= len && utf8_valid(s.substr(i, len))) {
            out.append(s.substr(i, len));
            i += len;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
    return out;
}

Result<Json> to_json(const Value& v, BlobPolicy blobs) {
    switch (v.type()) {
        case Type::null: return Json();
        case Type::integer: return Json(static_cast<long long>(*v.as_int()));
        case Type::real: return Json(*v.as_double());
        case Type::text: return Json(repair_utf8(*v.as_text()));
        case Type::blob:
            if (blobs == BlobPolicy::error) return fail("type", "a BLOB value cannot be JSON", 500);
            return Json();
    }
    return Json();
}

Result<Json> to_json(const Row& row, BlobPolicy blobs) {
    Json obj = Json::object();
    const auto names = row.names();
    for (std::size_t i = 0; i < row.size() && i < names.size(); ++i) {
        const Value& v = row.at(i);
        if (v.type() == Type::blob && blobs == BlobPolicy::omit) {
            (void)obj.erase(names[i]);   // a later duplicate replaces an earlier one in dict(row) too
            continue;
        }
        auto j = to_json(v, blobs);
        if (!j) return fail("type", std::format("column {}: {}", names[i], j.error().message), 500);
        obj.set(repair_utf8(names[i]), std::move(*j));
    }
    return obj;
}

Result<Json> to_json(std::span<const Row> rows, BlobPolicy blobs) {
    Json arr = Json::array();
    for (const auto& r : rows) {
        auto j = to_json(r, blobs);
        if (!j) return j;
        arr.push_back(std::move(*j));
    }
    return arr;
}

Result<Value> to_value(const Json& j) {
    switch (j.kind()) {
        case Json::Kind::null: return Value();
        case Json::Kind::boolean: return Value(j.bool_or(false));
        case Json::Kind::integer: return Value(static_cast<long long>(j.int_or(0)));
        case Json::Kind::real: return Value(j.double_or(0.0));
        case Json::Kind::string: return Value(j.str());
        case Json::Kind::array:
        case Json::Kind::object: return fail("type", "an array or object cannot be bound; bind json_text() instead", 400);
    }
    return Value();
}

Result<Params> to_params(const Json& array) {
    if (!array.is_array()) return fail("type", "parameters must be a JSON array", 400);
    Params out;
    out.reserve(array.size());
    for (const auto& item : array.items()) {
        auto v = to_value(item);
        if (!v) return std::unexpected(v.error());
        out.push_back(std::move(*v));
    }
    return out;
}

Value json_text(const Json& value) { return Value(value.dump()); }

Result<Json> kv_get(Database& db, std::string_view key, Json fallback) {
    auto text = db.kv_get_text(key);
    if (!text) return std::unexpected(text.error());
    if (!*text) return fallback;
    auto parsed = Json::parse(**text);
    if (!parsed) return fallback;   // Python: json.loads raised ValueError -> default
    return std::move(*parsed);
}

Status kv_set(Database& db, std::string_view key, const Json& value) { return db.kv_set_text(key, value.dump()); }

}   // namespace astrala::db

#!/bin/zsh
# C++ <-> Python data-folder check of the auth package against goldens the Python reference made once on 2026-12-10
# (see cpp/docs/status/cleanup2.md; no Python is run). $1 = auth_crosscheck binary, $2 = scratch folder (under
# .test-data/). Never touches data/, a keychain or a port.
#   fixtures/python_data.db.gz  a data folder's astrala.db after `server.py --create-admin admin@example.com` and the
#                               removed crosscheck.py `make` (sessions, a revoked session, a TOTP account, an API key)
#   fixtures/python_data.json   the raw values Python handed out for it (+ made_at, the clock of that moment)
#   fixtures/python_login.html, python_error.html   Python's Jinja output for the login and error pages
# 1. C++ reads the Python data.  2. C++ writes its own data: the rows are stored exactly as Python stores them
# (sha256 hex of session / API key / invitation tokens, key prefix, JSON columns, scrypt hash form, base32 TOTP
# secret) and pass every assertion crosscheck.py made.  3. The pages are byte-identical to Python's.
setopt err_exit no_unset pipe_fail extended_glob
TOOL="$1"
SCRATCH="$2"
HERE="${0:A:h}"
REPO="${HERE:h:h:h}"
FIX="$HERE/fixtures"
case "$SCRATCH" in */.test-data/*) ;; *) print "scratch must be under .test-data/"; exit 2;; esac
rm -rf "$SCRATCH"
mkdir -p "$SCRATCH/data" "$SCRATCH/pages"
DB="$SCRATCH/data/astrala.db"
/usr/bin/gunzip -c "$FIX/python_data.db.gz" > "$DB"
chmod 600 "$DB"
fail() { print -r -- "FAIL: $*"; exit 1; }
q() { /usr/bin/sqlite3 "$DB" "$1"; }
if [[ "$OSTYPE" == darwin* ]]; then sha256() { /usr/bin/shasum -a 256; }; else sha256() { sha256sum; }; fi
sha() { print -rn -- "$1" | sha256 | cut -d' ' -f1; }
# A top-level value of a JSON file (SQLite's JSON functions, so the same on every system)
jget() { /usr/bin/sqlite3 :memory: "SELECT json_extract(CAST(readfile('$1') AS TEXT), '$.$2')"; }

print "== C++ reads the Python data"
"$TOOL" verify-python "$DB" "$FIX/python_data.json"
admin_hash_before="$(q "SELECT password_hash FROM users WHERE id='owner'")"

print "== C++ writes its own"
"$TOOL" write-cpp "$DB" "$SCRATCH/cpp.json"
J="$SCRATCH/cpp.json"
uid="$(q "SELECT id FROM users WHERE email='cpp@example.com'")"
[[ "$uid" == u_[0-9a-f](#c20) ]] || fail "user id form: $uid"
row="$(q "SELECT role, email_verified, disabled, totp_secret, settings FROM users WHERE id='$uid'")"
[[ "$row" == "user|1|0|$(jget "$J" totp_secret)|"* ]] || fail "user row: $row"
[[ "$(jget "$J" totp_secret)" == [A-Z2-7](#c32) ]] || fail "TOTP secret is not 32 base32 characters"
settings="$(q "SELECT settings FROM users WHERE id='$uid'")"
[[ "$settings" == '{"theme": "dark", "n": [1, 2.5]}' || "$settings" == '{"theme":"dark","n":[1,2.5]}' ]] || fail "settings: $settings"
ph="$(q "SELECT password_hash FROM users WHERE id='$uid'")"
[[ "$ph" == 'scrypt$n=32768,r=8,p=3$'[A-Za-z0-9+/](#c22)'==$'[A-Za-z0-9+/](#c43)'=' ]] || fail "password hash form: $ph"
admin_hash="$(q "SELECT password_hash FROM users WHERE id='owner'")"
[[ "$admin_hash" != "$admin_hash_before" && "$admin_hash" == 'scrypt$n=32768,r=8,p=3$'* ]] || fail "admin password not rehashed"
s="$(q "SELECT user_id, csrf, expires > created, ip, user_agent FROM auth_sessions WHERE id_hash='$(sha "$(jget "$J" session)")'")"
[[ "$s" == "$uid|$(jget "$J" csrf)|1|198.51.100.1|c++" ]] || fail "session row: $s"
[[ -z "$(q "SELECT 1 FROM auth_sessions WHERE id_hash='$(sha "$(jget "$J" revoked)")'")" ]] || fail "revoked session still stored"
key="$(jget "$J" api_key)"
k="$(q "SELECT user_id, prefix, rpm, models, surfaces, disabled, round(expires - created) FROM api_keys WHERE key_hash='$(sha "$key")'")"
[[ "$k" == "$uid|${key[1,9]}|5|[\"mlx::*\"]|[\"anthropic\"]|0|864000.0" ]] || fail "api key row: $k"
i="$(q "SELECT email, role, used_at IS NULL, expires > strftime('%s','now') FROM invitations WHERE token_hash='$(sha "$(jget "$J" invite)")'")"
[[ "$i" == "invitee@example.com|builder|1|1" ]] || fail "invitation row: $i"
"$TOOL" verify-cpp "$DB" "$J"

print "== the login and error pages match Python's Jinja output"
"$TOOL" render "$REPO" "$SCRATCH/pages"
cmp "$SCRATCH/pages/login.html" "$FIX/python_login.html" || fail "login page differs"
cmp "$SCRATCH/pages/error.html" "$FIX/python_error.html" || fail "error page differs"
print "crosscheck passed"

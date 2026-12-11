#!/bin/zsh
# C++ <-> Python interoperability of astrala.db against goldens made once by the Python reference on 2026-12-10
# (run by ctest as `db_interop`; see cpp/docs/status/cleanup2.md). No Python is run.
#   interop.zsh <db_tool> <scratch dir>
# fixtures/python_core.fingerprint   schema of a database the Python DB() created (core migrations 1-3 only)
# fixtures/python_schema.fingerprint schema after Python `import server` (every feature's tables)
# fixtures/python_first.db.gz        a Python-created database (import server) with Python-written sample rows
# fixtures/cpp_sample_rows.txt       the rows C++ write-sample stores, as sqlite3 prints them; Python's astrala.db
#                                    read exactly these rows back (and its usage trigger fired) on 2026-12-10
# 1. C++ creates the database: migrations 1-3, 0600, and exactly the schema Python's core migrations make.
# 2. On the Python-created database C++ migrates nothing, keeps the schema, reads Python's rows and writes rows
#    stored exactly as in the golden.
setopt err_exit no_unset pipe_fail
TOOL="$1"
DIR="$2"
ROOT="${0:A:h:h:h:h}"
FIX="$ROOT/cpp/tests/db/fixtures"
case "$DIR" in */.test-data/cpp-db/*) ;; *) print "refusing scratch dir outside .test-data/cpp-db: $DIR"; exit 1 ;; esac
rm -rf "$DIR"
mkdir -p "$DIR/cpp_first" "$DIR/py_first"
fail() { print -r -- "FAIL: $*"; exit 1; }

# ---- 1. C++ first
out="$("$TOOL" apply-core "$DIR/cpp_first/astrala.db")"
[[ "$out" == "migrated=[1,2,3] user_version=3" ]] || fail "C++ fresh apply: $out"
mode() { if [[ "$OSTYPE" == darwin* ]]; then stat -f %Lp "$1"; else stat -c %a "$1"; fi; }
[[ "$(mode "$DIR/cpp_first/astrala.db")" == "600" ]] || fail "C++-created file is not 0600"
"$TOOL" fingerprint "$DIR/cpp_first/astrala.db" > "$DIR/cpp_first.fingerprint"
cmp -s "$DIR/cpp_first.fingerprint" "$FIX/python_core.fingerprint" || {
    diff "$FIX/python_core.fingerprint" "$DIR/cpp_first.fingerprint" | head -20; fail "C++ core schema differs from Python's"; }
out="$("$TOOL" apply-core "$DIR/cpp_first/astrala.db")"
[[ "$out" == "migrated=[] user_version=3" ]] || fail "C++ re-apply: $out"

# ---- 2. Python first
DB="$DIR/py_first/astrala.db"
/usr/bin/gunzip -c "$FIX/python_first.db.gz" > "$DB"
"$TOOL" fingerprint "$DB" | cmp -s - "$FIX/python_schema.fingerprint" || fail "golden database differs from python_schema.fingerprint"
out="$("$TOOL" apply-core "$DB")"
[[ "$out" == "migrated=[] user_version=3" ]] || fail "C++ on a Python-created database: $out"
"$TOOL" fingerprint "$DB" | cmp -s - "$FIX/python_schema.fingerprint" || fail "C++ changed the Python schema"
read_out="$("$TOOL" read-sample "$DB")"
print -r -- "$read_out" | grep -qx "title=Hello from Python é" || fail "C++ reads the session title: $read_out"
print -r -- "$read_out" | grep -qx "user=owner" || fail "C++ reads the session owner: $read_out"
print -r -- "$read_out" | grep -qF 'kv={"from": "python", "list": [1, 2.5, null], "text": "ü"}' || fail "C++ reads kv: $read_out"
print -r -- "$read_out" | grep -qx "emb=0.5,1.5,-2" || fail "C++ reads the embedding: $read_out"
"$TOOL" write-sample "$DB" >/dev/null || fail "C++ writes the sample"
rows="$(/usr/bin/sqlite3 "$DB" "SELECT 'kv', v FROM kv WHERE k='cpp.sample';
SELECT 'replies', user_id, model, output_tokens, prompt_tokens FROM replies WHERE user_id='cpp-user';
SELECT 'usage', SUM(tokens) FROM usage_ledger WHERE user_id='cpp-user';
SELECT 'kb', text, hex(emb), ord FROM kb_chunks WHERE kb_id='kb-cpp';
SELECT 'session', title FROM sessions WHERE id='py-chat';
PRAGMA integrity_check;")"
[[ "$rows" == "$(<"$FIX/cpp_sample_rows.txt")" ]] || { print -r -- "$rows"; fail "rows written by C++ differ from the golden"; }
"$TOOL" fingerprint "$DB" | cmp -s - "$FIX/python_schema.fingerprint" || fail "schema changed after C++ wrote"
"$TOOL" integrity "$DB" >/dev/null || fail "integrity after both"
print "interop ok"

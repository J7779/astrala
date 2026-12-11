#!/bin/zsh
# Real-model end-to-end suite: chat, agents and tools, API compatibility, image/video/speech/music, and the owner's
# Qwen4-35B-A3B preset, on the real engines (engines/build/bin/astrala-engine) and the models already in the Hugging
# Face cache. Downloads nothing. Every server gets a fresh ASTRALA_DATA under .test-data/realmodels/; the owner's data,
# ./data, ./models and ./dist are never used, and no request goes to the Astrala on port 8080.
#
# Runs the tests ONE AT A TIME (one big model in memory at a time); each test checks available memory before a load and
# skips with the reason when it cannot fit.
#
#   cpp/tests/run_real_models.sh                 build (Release, cpp/build-final-rel) and run everything (~25-45 min)
#   ASTRALA_REAL_SKIP_SLOW=1 cpp/tests/run_real_models.sh    skip the 35B preset and the Wan video clip
#   ASTRALA_REAL_ONLY=chat,api cpp/tests/run_real_models.sh  only test_real_chat and test_real_api
#   ASTRALA_REAL_NO_BUILD=1                      use the binaries already built
#
# Logs: .test-data/realmodels/logs/<test>.log, <test>.xml (JUnit), metrics.tsv; a summary table at the end.
# Not run here: the older real tests (test_chatcore_real asks port 8080 for its status; test_imagegen_real points the
# server at the owner's Hugging Face cache; test_smoke_real_model uses a Python custom tool) -- see their files.
set -u
setopt pipe_fail 2>/dev/null
zmodload zsh/datetime   # EPOCHREALTIME

ROOT=${0:A:h:h:h}
CPP=$ROOT/cpp
BUILD=${ASTRALA_REAL_BUILD_DIR:-$CPP/build-final-rel}
OUT=$ROOT/.test-data/realmodels
LOGS=$OUT/logs
TESTS=(chat agent_tools api media owner35b)

export ASTRALA_REAL_MODEL=1
export ASTRALA_KIT_OWNER=realmodels
export ASTRALA_ENGINES_DIR=${ASTRALA_ENGINES_DIR:-$ROOT/engines/build/bin}
export ASTRALA_REAL_METRICS=$LOGS/metrics.tsv
export ASTRALA_KIT_RESULTS_DIR=$LOGS

if [[ ! -x $ASTRALA_ENGINES_DIR/astrala-engine ]]; then
    print -u2 "astrala-engine not found in $ASTRALA_ENGINES_DIR (build engines/ first)"
    exit 2
fi
if [[ -n ${ASTRALA_REAL_ONLY:-} ]]; then
    TESTS=(${(s:,:)ASTRALA_REAL_ONLY})
fi

mkdir -p $LOGS
: > $ASTRALA_REAL_METRICS

if [[ -z ${ASTRALA_REAL_NO_BUILD:-} ]]; then
    print "== building (Release) in $BUILD"
    [[ -f $BUILD/CMakeCache.txt ]] || cmake -S $CPP -B $BUILD -DCMAKE_BUILD_TYPE=Release > $LOGS/configure.log 2>&1 || { print -u2 "configure failed: $LOGS/configure.log"; exit 2; }
    cmake -S $CPP -B $BUILD > $LOGS/configure.log 2>&1 || { print -u2 "configure failed: $LOGS/configure.log"; exit 2; }
    targets=(astrala-server astrala-fake-mcp-stdio)
    for t in $TESTS; do targets+=(http_integration_test_real_$t); done
    cmake --build $BUILD -j ${ASTRALA_REAL_JOBS:-8} --target $targets > $LOGS/build.log 2>&1 || { print -u2 "build failed: $LOGS/build.log"; tail -30 $LOGS/build.log; exit 2; }
fi

avail_gb() {
    vm_stat | awk '/page size/ {ps=$8} /Pages free/ {f=$3} /speculative/ {s=$3} /File-backed/ {fb=$3} END {printf "%.1f", (f+s+fb)*ps/1e9}'
}

typeset -a ROWS
overall=0
for t in $TESTS; do
    bin=$BUILD/src/http_suite/http_integration_test_real_$t
    if [[ ! -x $bin ]]; then
        print -u2 "missing $bin"
        overall=1
        continue
    fi
    print "== test_real_$t (available memory $(avail_gb) GB)"
    start=$EPOCHREALTIME
    $bin --junit $LOGS/test_real_$t.xml > $LOGS/test_real_$t.log 2>&1
    rc=$?
    secs=$(( EPOCHREALTIME - start ))
    grep -E '^(PASSED|FAILED|SKIPPED)|^  FAILED' $LOGS/test_real_$t.log | sed 's/^/   /' | cut -c1-220
    (( rc != 0 && rc != 77 )) && overall=1
    printf "   -> exit %d in %.0f s\n" $rc $secs
done

print
print "== summary (per test; log: $LOGS)"
printf "%-62s %-8s %8s %9s\n" TEST RESULT SECONDS TOK/S
for t in $TESTS; do
    log=$LOGS/test_real_$t.log
    [[ -f $log ]] || continue
    grep -E '^(PASSED|FAILED|SKIPPED) ' $log | while IFS= read -r line; do
        res=${line%% *}
        rest=${line#* }
        name=${rest%%[ :]*}
        secs=$(print -r -- "$line" | sed -nE 's/.*\(([0-9.]+)s\)$/\1/p')
        tps=$(awk -F'\t' -v n="$name" '$1==n && $2 ~ /tok_per_s$/ {printf "%s%s", sep, $3; sep=","}' $ASTRALA_REAL_METRICS)
        printf "%-62s %-8s %8s %9s\n" $name $res ${secs:--} ${tps:--}
    done
done
print
print "== metrics ($ASTRALA_REAL_METRICS)"
awk -F'\t' '{printf "  %-55s %-32s %s\n", $1, $2, substr($3, 1, 140)}' $ASTRALA_REAL_METRICS
exit $overall

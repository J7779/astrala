# Astrala helper protocol, version 1

The boundary between the C++ core and everything that stays in Python (MLX chat/vision, MLX speech, voice cloning,
music, 3D, MLX conversion, browser, templates, interpreter). Client: `astrala::proc::Helper`
(`cpp/include/astrala/proc/helper.hpp`). Python side: `cpp/helpers/astrala_helper.py` (standard library only).
Test fixture (never shipped): `cpp/tests/proc/fixtures/demo_helper.py`; Python tests in `cpp/tests/proc/python/`.

## Transport
- The core starts the helper with an argument vector (never a shell), in its own session/process group, with an
  explicit environment, stdin and stdout as pipes, stderr as a pipe into a log file.
- Core → helper on the helper's **stdin**; helper → core on its **stdout**. Each message is one JSON object encoded as
  UTF-8 on one line terminated by `\n`. No message may exceed **1 MiB** (1 048 576 bytes without the `\n`;
  `ASTRALA_HELPER_MAX_LINE` tells the helper the limit in force).
- **stderr** is free text. The core writes it to `HelperConfig::log_path`, which is renamed to `<log>.1` at each start
  and whenever it exceeds `max_log_bytes` (10 MiB). The Python base moves the protocol stream to a private descriptor
  and points fd 1 at stderr, so `print()` and C-level writes to stdout from libraries end up in the log.
- **Binary or large data never goes over the pipes.** The core creates one private temp directory per `Helper`
  (mode 0700, `astrala-helper-XXXXXX` under `temp_root`, removed at shutdown) and passes it as `ASTRALA_HELPER_TMP`;
  requests and results carry file paths inside it. The helper checks every path it is given lies inside it
  (`Request.resolve_path`, symlinks resolved). The helper's working directory is that temp directory unless the core
  sets another.

## Environment set by the core
| variable | meaning |
|---|---|
| `ASTRALA_HELPER_PROTOCOL` | `1` |
| `ASTRALA_HELPER_TMP` | the private temp directory |
| `ASTRALA_HELPER_HEARTBEAT` | seconds between heartbeats (decimal, e.g. `2.000`) |
| `ASTRALA_HELPER_MAX_LINE` | line limit in bytes |
| `PYTHONUNBUFFERED` | `1` |
| `ASTRALA_MODELSAFETY` | optional: path of `astrala/modelsafety.py` for the model guard |

Everything else comes from `HelperConfig::env` (build it with `Environment::engine()` or `from_parent({...})` and
`harden_for_models()` for helpers that load models; never the server's whole environment).

## Messages, helper → core
| message | when |
|---|---|
| `{"hello":{"protocol":1,"helper":"<name>","pid":<int>,"methods":[...],"capabilities":{...},"model_guard":<bool>}}` | first line, exactly once, within `start_timeout` (60 s) |
| `{"heartbeat":<int>}` | every `ASTRALA_HELPER_HEARTBEAT` seconds |
| `{"id":<id>,"event":"<name>","data":<any>}` | progress, tokens, … for request `id` (`data` optional, null) |
| `{"id":<id>,"result":<any>}` | final success of request `id` |
| `{"id":<id>,"error":{"code":"<code>","message":"<text>"}}` | final failure of request `id` |
| `{"id":<id>,"ask":<ask id>,"question":"<name>","data":<any>}` | a question to the core while handling request `id` |

`hello` may carry more keys (ignored); every other message has exactly the keys shown. Names (event, error code,
question) are 1..64 bytes; error messages at most 16 KiB.

## Messages, core → helper
| message | meaning |
|---|---|
| `{"id":<id>,"method":"<name>","params":{...}}` | a request; `params` is an object |
| `{"cancel":<id>}` | stop request `id` (the helper answers it with error `cancelled`, which the core ignores) |
| `{"answer":<ask id>,"result":<any>}` | the core's answer to a question |
| `{"answer":<ask id>,"error":{"code":"denied","message":"…"}}` | the core refuses / cannot answer |
| `{"shutdown":true}` | finish: cancel running work, exit 0 |

Ids: integers 1 … 2^53−1. Request ids are chosen by the core (increasing per `Helper`); ask ids by the helper
(increasing per helper process). Many requests are in flight at once; the helper runs each on a worker thread
(`max_workers`, default 4) and answers in any order.

## Questions from the helper to the core (ask / answer)
For decisions that must stay in C++ (the browser helper: "may this page load URL X?" — netguard's SSRF check).
- The helper sends `ask` tied to the request it is handling. The core hands the question to that call's
  `CallOptions::on_ask` **on the calling thread** and writes the answer. Without `on_ask`, the answer is error
  `denied`.
- A question for a request the core no longer waits for (finished, timed out, cancelled, unknown id) is answered
  `denied` at once. Questions still queued when a call ends are answered `denied`.
- Bounds: the core queues at most **64** unanswered questions per call (more are answered `denied` at once); the
  Python side lets at most **16** questions per helper process wait (`MAX_PENDING_ASKS`; a further `ask()` raises
  `too_many_asks`).
- **No answer means deny**: `Request.ask(question, data, timeout=30)` raises `HelperError("denied")` when the timeout
  passes, raises the core's error (`denied`) when refused, and raises `Cancelled` if the request is cancelled while it
  waits. Helpers must treat every error from `ask()` as a refusal.
- An answer nobody waits for is ignored (logged).

## Error codes
Helper → core (in `error.code`): `unknown_method`, `bad_request` (invalid params, path outside the temp dir, id in
use), `cancelled`, `failed` (an exception; message `Type: text`), `unsafe_model` (the model guard refused a pickle),
`bad_result` (result not JSON, NaN), `too_large` (message over the line limit), and any code a method raises with
`HelperError(code, message)`.

What `Helper::call()` returns: the helper's `{code, message}` unchanged; `timeout` (504) the call's deadline passed —
`{"cancel":id}` was sent; `cancelled` the stop token fired — `{"cancel":id}` was sent; `unavailable` (503) the helper
could not start, died, was restarted, or is inside its restart backoff; `limit` (503) the helper was killed for
exceeding `memory_limit`; `shutdown` (503) `shutdown()` ran; `invalid` the request line would exceed the limit, params
not an object, bad method name.

## Strict framing (core side)
The helper is treated as crashed — its process group is killed, every pending call of it fails `unavailable`, and the
next call restarts it after the backoff — when:
- a line exceeds the limit (the reader keeps at most `max_line` bytes of it in memory);
- a line is not valid JSON, not an object, or matches none of the shapes above (unknown keys, wrong types, zero or
  more than one of event/result/error/ask, unsupported protocol version);
- the first line is not `hello`, or a second `hello` arrives;
- no line at all (heartbeats included) arrives for `heartbeat_timeout` (20 s);
- stdout reaches end of file (the helper exited);
- its resident memory exceeds `memory_limit` (probe every `memory_poll`, `proc_pid_rusage`: max(footprint, resident)).

Messages with an id the core does not wait for are ignored (questions: denied). Restart backoff: 0.5 s after the first
crash, doubled per crash up to 30 s, reset by any successful result. A call made during the backoff waits for it if
its own deadline allows, else fails `unavailable` ("restarting after a crash").

## Helper side behaviour (Python base)
- Lines from the core that are not JSON, not objects, without a valid id, or over the limit are skipped and logged;
  the helper keeps serving. A request with an id but wrong `method`/`params` types gets `bad_request`.
- **Ending is bounded** (`HOST_GONE_GRACE` = 5 s, a constant). From the moment the helper decides to end it accepts
  no new request (a request that still arrives gets error `unavailable`), and the process leaves with `os._exit(0)`
  at the latest 5 s later, whatever its worker threads are doing:
  - **end of stdin** — the host is gone (e.g. the server was killed): running requests are cancelled at once (no
    result can reach a dead host), get up to 5 s to return, then the process exits;
  - **parent watch** — every `PARENT_POLL` = 2 s the helper compares `os.getppid()` with its parent at start; a
    change means the host died without the pipe closing (its write end inherited by another process): same as end
    of stdin. Worst case after a host's death: 2 s + 5 s;
  - **`{"shutdown":true}`** — the host is alive: running requests may finish and deliver their results within the
    5 s; those still running are then cancelled (0.5 s more) and the process exits. The core's own
    `shutdown_grace` (5 s) then SIGTERM/SIGKILL of the group stays the outer bound.
- `model_guard=True`: before `hello`, loads `astrala/modelsafety.py` by path (`ASTRALA_MODELSAFETY` or
  `<repo>/astrala/modelsafety.py`) and calls `install_process_guard()` (pickle loading refused in every thread,
  `torch.load` weights-only, remote model code blocked). If the file is missing the helper exits 3 without `hello`
  (fails closed). Call `helper.guard.install_process_guard()` again after importing torch/transformers.

## Lifecycle (core side)
1. Lazy start on the first `call()` (or `start()`): spawn, wait for `hello` (`start_timeout`).
2. Calls are multiplexed by id; events and questions are delivered on each caller's thread, in order.
3. `shutdown()` (also the destructor): pending calls fail `shutdown`, `{"shutdown":true}`, stdin closed,
   `shutdown_grace` (5 s), then SIGTERM/SIGKILL to the whole group; the temp directory is removed.
4. `kill()`: SIGKILL to the group now; the next call restarts.
5. Optional guardian (`HelperConfig::guardian`): `<server> --astrala-guardian <server pid> <helper pid>` stops the helper
   if the server dies, even by SIGKILL. Independently, a helper whose stdin closes exits by itself.

## Example
```
helper: {"hello":{"protocol":1,"helper":"speech","pid":4242,"methods":["synthesize"],"capabilities":{},"model_guard":true}}
core:   {"id":1,"method":"synthesize","params":{"text":"Hi","out_dir":"/…/astrala-helper-Ab12Cd"}}
helper: {"id":1,"event":"progress","data":{"done":1,"total":3}}
helper: {"heartbeat":1}
helper: {"id":1,"result":{"path":"/…/astrala-helper-Ab12Cd/synthesize-9f….wav","seconds":1.2}}
core:   {"id":2,"method":"render","params":{"url":"https://example.com/"}}
helper: {"id":2,"ask":1,"question":"may_load","data":{"url":"https://cdn.example.com/a.js"}}
core:   {"answer":1,"result":true}
core:   {"cancel":2}
helper: {"id":2,"error":{"code":"cancelled","message":"cancelled"}}
core:   {"shutdown":true}
```

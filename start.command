#!/bin/zsh
# Start Astrala from the source tree (the C++ server). Double-click in Finder, or run from a terminal.
# Any arguments are passed to astrala-server, e.g.  ./start.command --host 0.0.0.0
# The server is built in Release into cpp/build-release the first time (cmake and the Xcode command-line tools).
cd "$(dirname "$0")" || exit 1

server=cpp/build-release/src/server/astrala-server
if [[ ! -x $server ]]; then
  echo "Building the Astrala server (first start; a few minutes)..."
  cmake -S cpp -B cpp/build-release -DCMAKE_BUILD_TYPE=Release >/dev/null &&
    cmake --build cpp/build-release -j 6 --target astrala-server interpreter custom_tool template browser || exit 1
fi

port=8080
args=("$@")
for ((i = 1; i <= $#args; i++)); do
  [[ ${args[i]} == --port ]] && port=${args[i+1]}
  [[ ${args[i]} == --port=* ]] && port=${args[i]#--port=}
done

# Open the browser once the server answers (skipped when a token is needed;
# the full link is printed below in that case).
if [[ " $* " != *" --host "* && " $* " != *" --token "* && " $* " != *"--host="* && " $* " != *"--token="* ]]; then
  (
    for _ in {1..60}; do
      sleep 0.5
      curl -s -o /dev/null "http://127.0.0.1:$port/api/status" && { open "http://127.0.0.1:$port/"; break; }
    done
  ) &
fi

export ASTRALA_ROOT="$PWD"
exec "$server" "$@"

#!/bin/bash
# Ctrl-C during `revet build` stops the build tool too. Exits 1 and prints "BUG:" when it does not.
#   ctrl_c.sh <revet> <framework> <scratch dir>
set -um # job control: the command below gets its own process group, as in a terminal
REVET=$1 WORK=$3
export REVET_FRAMEWORK=$2
rm -rf "$WORK" && mkdir -p "$WORK/bin"
# Stands in for every build tool: notes its pid, then works for a while.
for tool in conan cmake; do
    printf '#!/bin/bash\necho $$ >>"%s/pids"\nexec sleep 60\n' "$WORK" >"$WORK/bin/$tool"
    chmod +x "$WORK/bin/$tool"
done
cd "$WORK" && "$REVET" new demo --empty >/dev/null 2>&1 || { echo "revet new failed"; exit 2; }
rm -f "$WORK/pids"
cd demo || exit 2
# A shell starts background jobs with Ctrl-C ignored; perl puts the default back before running revet.
PATH="$WORK/bin:$PATH" perl -e '$SIG{INT} = "DEFAULT"; exec @ARGV' "$REVET" build >"$WORK/log" 2>&1 &
job=$!
for _ in $(seq 100); do [ -s "$WORK/pids" ] && break; sleep 0.1; done
[ -s "$WORK/pids" ] || { echo "the build never started a tool"; cat "$WORK/log"; exit 2; }
tool=$(tail -1 "$WORK/pids")
kill -INT -- "-$job" # what the terminal does on Ctrl-C
wait "$job" 2>/dev/null
sleep 0.5
if kill -0 "$tool" 2>/dev/null; then
    kill "$tool"
    echo "BUG: revet has exited but the build tool is still running"
    exit 1
fi
echo "the build stopped"

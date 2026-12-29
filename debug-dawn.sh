#!/usr/bin/env bash
#
# debug-dawn.sh — run DAWN under gdb so a fatal signal leaves a full,
# all-thread backtrace, without root and without core-file setup.
#
# Usage:
#   ./debug-dawn.sh                 # run ./build-debug/dawn under gdb
#   ./debug-dawn.sh -- --some-flag  # anything after `--` is passed to dawn
#
# Environment (all optional):
#   DAWN_BUILD_DIR  build directory holding the dawn binary (default: build-debug)
#   DAWN_LOG_DIR    where run logs and crash reports go (default: logs, created)
#
# Needs gdb (sudo apt install gdb).  Build with debug info for useful frames:
#   cmake --preset debug && make -C build-debug -j8
#
# Stop DAWN with Ctrl-C (or `kill -INT <pid>`): a clean stop, no crash file.  A crash
# report is written only on a real fatal signal (SIGSEGV/SIGABRT/SIGBUS/SIGILL/
# SIGFPE):
#   - crash report : <log dir>/crash_<ts>.txt   (attach this to a bug report)
#   - full run log : <log dir>/dawn_run_<ts>.log
# Relative DAWN_BUILD_DIR / DAWN_LOG_DIR are from this script's directory.
# A crash report holds variable values (bt full): check it for keys or tokens
# before posting it anywhere public.

set -u -o pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR" || exit 1

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
   sed -n '3,25p' "$0" | sed 's/^# \{0,1\}//'
   exit 0
fi

BUILD_DIR="${DAWN_BUILD_DIR:-build-debug}"
LOG_DIR="${DAWN_LOG_DIR:-logs}"
BIN="$BUILD_DIR/dawn"

if ! command -v gdb >/dev/null 2>&1; then
   echo "error: gdb not found; install it (e.g. sudo apt install gdb)" >&2
   exit 1
fi
if [[ ! -x "$BIN" ]]; then
   echo "error: $BIN not found; build first: cmake --preset debug && make -C build-debug -j8" >&2
   echo "       (or set DAWN_BUILD_DIR to the build directory holding dawn)" >&2
   exit 1
fi
if ! mkdir -p "$LOG_DIR"; then
   echo "error: cannot create log directory $LOG_DIR (set DAWN_LOG_DIR)" >&2
   exit 1
fi

# gdb 12 renamed "set logging on/off" to "set logging enabled on/off".
GDB_MAJOR="$(gdb --version | head -1 | grep -oE '[0-9]+\.[0-9]+' | head -1 | cut -d. -f1)"
if [[ "${GDB_MAJOR:-0}" -ge 12 ]]; then
   LOG_ON="set logging enabled on"
   LOG_OFF="set logging enabled off"
else
   LOG_ON="set logging on"
   LOG_OFF="set logging off"
fi

# Libraries installed from source (whisper.cpp, onnxruntime, ...) live here.
if [[ -d /usr/local/lib ]]; then
   export LD_LIBRARY_PATH="/usr/local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
ulimit -c unlimited 2>/dev/null || true

TS="$(date +%Y%m%d_%H%M%S)"
LOG="$LOG_DIR/dawn_run_${TS}.log"
CRASH="$LOG_DIR/crash_${TS}.txt"

DAWN_ARGS=()
if [[ "${1:-}" == "--" ]]; then
   shift
   DAWN_ARGS=("$@")
fi

echo "=== debug-dawn.sh ==============================================" | tee "$LOG"
echo "binary : $BIN" | tee -a "$LOG"
echo "log    : $LOG" | tee -a "$LOG"
echo "crash  : $CRASH  (written ONLY on a real fatal signal)" | tee -a "$LOG"
echo "gdb    : $(gdb --version | head -1)" | tee -a "$LOG"
echo "Ctrl-C (or kill -INT <pid>) = clean shutdown, no crash file." | tee -a "$LOG"
echo "===============================================================" | tee -a "$LOG"

# Signal policy under gdb:
#   * BENIGN — must pass through silently or gdb freezes / falsely reports a
#     routine event as a crash:
#       SIGPIPE  broken pipe on a client socket write (routine for a net daemon)
#       SIGINT   your Ctrl-C  -> DAWN's own handler shuts down cleanly
#       SIGTERM  `kill <pid>`: passed to DAWN as is (it ends DAWN without its shutdown)
#       SIGHUP   terminal/ssh closing
#       SIG32/33 glibc internal pthread signals (SIGCANCEL/SIGSETXID)
#       SIG34-40 realtime range CUDA / the NVIDIA driver / libgomp use
#   * FATAL — SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE keep gdb's default (stop).
#     Those are the ONLY signals that reach the dump block, and the crash file
#     is gated on $_siginfo being present so a clean exit never writes one.
GDB_CMDS="$(mktemp "${TMPDIR:-/tmp}/debug-dawn.XXXXXX.gdb")" || exit 1
trap 'rm -f "$GDB_CMDS"' EXIT
# A command file, not -ex arguments: gdb only groups if/else/end read as a script.
cat >"$GDB_CMDS" <<EOF
set pagination off
set confirm off
set print pretty on
set print frame-arguments scalars
set backtrace past-main on
set logging overwrite on
handle SIGPIPE SIGINT SIGTERM SIGHUP nostop noprint pass
handle SIG32 SIG33 SIG34 SIG35 SIG36 SIG37 SIG38 SIG39 SIG40 nostop noprint pass
run
if !\$_isvoid(\$_siginfo)
  printf "\n########## DAWN FATAL SIGNAL ##########\n"
  set logging file $CRASH
  $LOG_ON
  printf "DAWN crash report — fatal signal caught under gdb\n"
  printf "binary: %s\n\n", "$BIN"
  printf "===== faulting thread =====\n"
  bt full
  printf "\n===== all threads =====\n"
  thread apply all bt full
  printf "\n===== registers =====\n"
  info registers
  printf "\n===== instructions around PC =====\n"
  x/12i \$pc
  $LOG_OFF
  printf "\nCrash report written to: %s\n", "$CRASH"
  kill
else
  printf "\nDAWN stopped cleanly — no crash.\n"
end
EOF

gdb -q -batch -x "$GDB_CMDS" --args "$BIN" "${DAWN_ARGS[@]}" 2>&1 | tee -a "$LOG"

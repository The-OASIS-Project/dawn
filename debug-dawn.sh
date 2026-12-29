#!/usr/bin/env bash
#
# debug-dawn.sh — launch DAWN under gdb so any FATAL signal leaves a full,
# all-thread backtrace, without needing root or fighting apport for core files.
#
# Usage:
#   ./debug-dawn.sh                 # run under gdb, capture crash backtraces
#   ./debug-dawn.sh -- --some-flag  # anything after `--` is passed to dawn
#
# Shut DAWN down with Ctrl-C (or `kill <pid>`); that is a clean stop, NOT a crash,
# and produces no crash file. A crash report is written ONLY on a real fatal
# signal (SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE):
#   - standalone report : logs/crash_<ts>.txt   <-- paste this
#   - full run log       : logs/dawn_run_<ts>.log
#
# This is a LOCAL dev helper. It is not meant to be committed.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR" || exit 1

BIN="./build-debug/dawn"
if [[ ! -x "$BIN" ]]; then
   echo "error: $BIN not found — build first:  cmake --preset debug && make -C build-debug -j8" >&2
   exit 1
fi

export LD_LIBRARY_PATH="/usr/local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ulimit -c unlimited 2>/dev/null || true

TS="$(date +%Y%m%d_%H%M%S)"
mkdir -p logs
LOG="logs/dawn_run_${TS}.log"
CRASH="logs/crash_${TS}.txt"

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
echo "Ctrl-C (or kill <pid>) = clean shutdown, no crash file." | tee -a "$LOG"
echo "===============================================================" | tee -a "$LOG"

# Signal policy under gdb:
#   * BENIGN — must pass through silently or gdb freezes / falsely reports a
#     routine event as a crash:
#       SIGPIPE  broken pipe on a client socket write (routine for a net daemon)
#       SIGINT   your Ctrl-C  -> DAWN's own handler shuts down cleanly
#       SIGTERM  `kill <pid>` -> same clean shutdown
#       SIGHUP   terminal/ssh closing
#       SIG32/33 glibc internal pthread signals (SIGCANCEL/SIGSETXID)
#       SIG34-40 realtime range CUDA / the NVIDIA driver / libgomp use
#   * FATAL — SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE keep gdb's default (stop).
#     Those are the ONLY signals that reach the dump block, and the crash file
#     is gated on $_siginfo being present so a clean exit never writes one.
exec gdb -q -batch \
   -ex "set pagination off" \
   -ex "set confirm off" \
   -ex "set print pretty on" \
   -ex "set print frame-arguments scalars" \
   -ex "set backtrace past-main on" \
   -ex "set logging overwrite on" \
   -ex "handle SIGPIPE SIGINT SIGTERM SIGHUP nostop noprint pass" \
   -ex "handle SIG32 SIG33 SIG34 SIG35 SIG36 SIG37 SIG38 SIG39 SIG40 nostop noprint pass" \
   -ex "run" \
   -ex "if !\$_isvoid(\$_siginfo)" \
   -ex "  printf \"\\n########## DAWN FATAL SIGNAL ##########\\n\"" \
   -ex "  set logging file $CRASH" \
   -ex "  set logging enabled on" \
   -ex "  printf \"DAWN crash report — fatal signal caught under gdb\\n\"" \
   -ex "  printf \"binary: $BIN\\n\\n\"" \
   -ex "  printf \"===== faulting thread =====\\n\"" \
   -ex "  bt full" \
   -ex "  printf \"\\n===== all threads =====\\n\"" \
   -ex "  thread apply all bt full" \
   -ex "  printf \"\\n===== registers =====\\n\"" \
   -ex "  info registers" \
   -ex "  printf \"\\n===== instructions around PC =====\\n\"" \
   -ex "  x/12i \$pc" \
   -ex "  set logging enabled off" \
   -ex "  printf \"\\nCrash report written to: $CRASH\\n\"" \
   -ex "  kill" \
   -ex "else" \
   -ex "  printf \"\\nDAWN stopped cleanly — no crash.\\n\"" \
   -ex "end" \
   --args "$BIN" "${DAWN_ARGS[@]}" 2>&1 | tee -a "$LOG"

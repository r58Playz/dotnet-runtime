#!/bin/bash
# Kill leftover build daemons before a measurement. Exit 0 = safe to measure.
#
# TWO hazards, both paid for:
#
# 1) preflight matches '[V]BCSCompiler|[M]SBuild.dll'. A filter that checks only the Roslyn half misses
#    the MSBuild half -- which voided R200's shadow_bytes=8000 arm: preflight warned, --force ran anyway,
#    and the daemon exited PARTWAY THROUGH, taxing that arm and not its control (CLAUDE.md predicts
#    exactly this).
#
# 2) A `-f` (full command line) match MATCHES THE SEARCHER. This has now bitten three times in one
#    session: twice as `pkill -f <pat>` killing the invoking shell (exit 144), and once here, where the
#    pattern sat in a heredoc and so became part of the outer shell's own argv. The bracket trick
#    ('[V]BCS') only defends against the literal pattern string, NOT against a shell whose argv happens
#    to contain the plain word. So: match the full command line to FIND candidates, then keep only
#    those whose comm is the daemon's own executable, and never kill self or an ancestor.
#
# 3) A daemon is LEFTOVER only when no build is running. MSBuild's worker nodes and the compiler server of a build in
#    flight match the same patterns, and killing them fails that build ("Child node exited prematurely", 2026-12-17: a
#    launcher's `wj fit` killed the runtime build 73 s in). So refuse, exit 1, while a build driver (build-dotnet.sh,
#    eng/build.sh, build.sh) or a main MSBuild process (MSBuild.dll without /nodemode, `dotnet build|msbuild|publish|
#    pack`) is alive; fit.sh then waits as it does for any other unfit state.
SELF=$$
ANC=" "; q=$$
while [ -n "$q" ] && [ "$q" -gt 1 ] 2>/dev/null; do ANC="$ANC$q "; q=$(ps -p "$q" -o ppid= 2>/dev/null | tr -d ' '); done
B=""
for p in $(pgrep -f 'build-dotnet\.sh|build\.sh|MSBuild\.dll|dotnet (build|msbuild|publish|pack)( |$)' 2>/dev/null); do
  case "$ANC" in *" $p "*) continue;; esac   # never self or an ancestor (its argv may hold the words)
  c=$(ps -p "$p" -o comm= 2>/dev/null); c=${c##*/}
  a=$(ps -p "$p" -o args= 2>/dev/null)
  read -r a0 a1 a2 _ <<< "$a"
  case "$c" in
    bash|sh)   # the script must BE the process: argv[0] or argv[1], not a word in a command string
      for x in "$a0" "$a1"; do case "$x" in *build-dotnet.sh|*/build.sh|build.sh) B="$B $p"; break;; esac; done ;;
    dotnet)    # a worker node (/nodemode) is what may be left over; the main MSBuild process means a build is running
      case "$a" in *[Nn]ode[Mm]ode*) ;; *)
        case "$a1" in *MSBuild.dll|build|msbuild|publish|pack) B="$B $p";; exec) case "$a2" in *MSBuild.dll) B="$B $p";; esac;; esac ;;
      esac ;;
  esac
done
B=$(echo $B)
[ -n "$B" ] && { echo "daemons: a build is in flight ($B) -- not killing; do not measure"; exit 1; }
for i in 1 2 3 4 5; do
  P=""
  # .NET 11's SDK runs a worker node as the MSBuild apphost, without "MSBuild.dll" in its command line
  for p in $(pgrep -f 'BCSCompiler|MSBuild\.dll|/MSBuild .*/nodemode' 2>/dev/null); do
    [ "$p" = "$SELF" ] && continue
    c=$(ps -p "$p" -o comm= 2>/dev/null)
    c=${c##*/}   # macOS prints comm as the full executable path; Linux as the name
    case "$c" in dotnet|VBCSCompiler|MSBuild) P="$P $p";; esac
  done
  P=$(echo $P)
  [ -z "$P" ] && { echo "daemons: clean"; exit 0; }
  echo "daemons: killing$P"
  for p in $P; do kill -9 "$p" 2>/dev/null; done
  sleep 2
done
echo "daemons: STILL ALIVE -- do not measure"; exit 1

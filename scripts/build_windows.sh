#!/bin/bash
# Copies the sources to a Windows computer, builds them there with Visual Studio 2022 and 2026
# side by side and runs the tests.
#
#   scripts/build_windows.sh [solution|cmake] [Release|Debug] [2022] [2026]
#
# WIN_HOST (user@address) and WIN_KEY (ssh key) say which computer, WIN_DIR the folder there and
# WIN_FFMPEG its FFmpeg, for the pictures in the editor. They come from the environment or from
# scripts/windows.local, which is not in git.
set -u
cd "$(dirname "$0")/.."
[ ! -f scripts/windows.local ] || . scripts/windows.local
host=${WIN_HOST:?Which computer? Set WIN_HOST=user@address, here or in scripts/windows.local}
key=${WIN_KEY:-$HOME/.ssh/id_rsa}
dir=${WIN_DIR:-C:/ts_edit_sender}
ffmpeg=${WIN_FFMPEG:-}
how=solution
config=Release
years=()
for a in "$@"; do
    case $a in
        solution|cmake) how=$a ;;
        Release|Debug) config=$a ;;
        2022|2026) years+=("$a") ;;
        *) echo "Not known: $a" >&2; exit 2 ;;
    esac
done
[ ${#years[@]} -gt 0 ] || years=(2022 2026)
remote() { ssh -i "$key" -o BatchMode=yes -o ConnectTimeout=20 "$host" "$@"; }

win=${dir//\//\\}
remote "if not exist $win\\src mkdir $win\\src" || exit 1
tar -cf - --exclude='./build*' --exclude=./out --exclude=./.git --exclude=./dist --exclude=./scripts/windows.local . | remote "tar -xf - -C $dir/src" || exit 1

logs=$(mktemp -d)
for y in "${years[@]}"; do
    remote "${ffmpeg:+set TseFFmpegDir=$ffmpeg&& }cd /d $win\\src && scripts\\build.bat $y $how $config" >"$logs/$y" 2>&1 &
    pids[$y]=$!
done
status=0
for y in "${years[@]}"; do
    wait "${pids[$y]}"; code=$?
    [ $code -eq 0 ] || status=1
    echo "===== Visual Studio $y, $how, $config: $([ $code -eq 0 ] && echo ok || echo "FAILED ($code)")"
    tr -d '\r' <"$logs/$y" | grep -vE '^\s*$|^\[[0-9]+/[0-9]+\] (Building|Automatic|Linking)|Start +[0-9]+:' | tail -${LINES_SHOWN:-45}
done
rm -r "$logs"
exit $status

#!/usr/bin/env bash
# ============================================================================
#  ../../dynamic_frame/scripts/cp2077_df_test/deploy_cp2077.sh
#
#  把当前 dynamic_frame/build 的产物 + df_test 测试脚本部署到 CP2077：
#    <game>\bin\x64\{fakerFG.dll,dxgi.dll,nvngx_dlssg.dll,xess_mfg_producer.dll,fakerFG.ini}
#    <game>\bin\x64\df_test\{dynamic_frame.exe,dynamic_frame_ui.exe,df_*.bat,README}
#
#  先做备份：<game>\bin\x64\df_test\backup_<时间戳>\
#  用法：
#    bash dynamic_frame/scripts/cp2077_df_test/deploy_cp2077.sh
#    GAME_DIR=/mnt/e/.../bin/x64 bash .../deploy_cp2077.sh
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DF="$(cd "$HERE/../.." && pwd)"          # dynamic_frame/
GAME_DIR="${GAME_DIR:-/mnt/e/SteamLibrary/steamapps/common/Cyberpunk 2077/bin/x64}"
DF_TEST="$GAME_DIR/df_test"

say() { printf '[deploy] %s\n' "$*"; }
die() { printf '[deploy] ERROR: %s\n' "$*" >&2; exit 1; }

[ -f "$GAME_DIR/Cyberpunk2077.exe" ] || die "not a CP2077 bin/x64 folder: $GAME_DIR"
for f in dynamic_frame.exe dynamic_frame_ui.exe fakerFG.dll xess_mfg_producer.dll; do
    [ -f "$DF/build/$f" ] || die "missing $DF/build/$f (run: bash dynamic_frame/build.sh all)"
done

# --- one consumer, no running game -----------------------------------------
if cmd.exe /c tasklist 2>/dev/null | grep -qi 'Cyberpunk2077.exe'; then
    die "Cyberpunk2077.exe is running - close the game first (DLLs are locked)"
fi
if cmd.exe /c tasklist 2>/dev/null | grep -qiE 'dynamic_frame\.exe|lock_frame\.exe'; then
    die "a consumer (dynamic_frame.exe / lock_frame.exe) is running - stop it first"
fi

TS="$(date +%Y%m%d_%H%M%S)"
mkdir -p "$DF_TEST"
BK="$DF_TEST/backup_$TS"

# --- backup what we are about to replace -----------------------------------
if [ "${SKIP_BACKUP:-0}" = "1" ]; then
    say "SKIP_BACKUP=1 - keeping the existing backup_* folder untouched"
else
mkdir -p "$BK"
for f in fakerFG.dll dxgi.dll nvngx_dlssg.dll xess_mfg_producer.dll fakerFG.ini; do
    if [ -f "$GAME_DIR/$f" ]; then
        cp -p "$GAME_DIR/$f" "$BK/$f"
        say "backup  $f"
    fi
done
BK_W="$(wslpath -w "$BK")"
GAME_W="$(wslpath -w "$GAME_DIR")"
cat > "$BK/RESTORE.txt" <<EOF
备份时间：$TS
这个目录是部署 dynamic_frame 之前游戏目录里的文件。

还原（先把游戏完全退出）：
  copy /y "$BK_W\\fakerFG.dll"             "$GAME_W\\fakerFG.dll"
  copy /y "$BK_W\\dxgi.dll"                "$GAME_W\\dxgi.dll"
  copy /y "$BK_W\\nvngx_dlssg.dll"         "$GAME_W\\nvngx_dlssg.dll"
  copy /y "$BK_W\\xess_mfg_producer.dll"   "$GAME_W\\xess_mfg_producer.dll"
  copy /y "$BK_W\\fakerFG.ini"             "$GAME_W\\fakerFG.ini"
然后删掉 "$GAME_W\\df_test" 目录（可选）。
EOF
say "backup -> $BK"
fi

# --- game-side payload ------------------------------------------------------
cp -f "$DF/build/fakerFG.dll" "$GAME_DIR/fakerFG.dll"
cp -f "$DF/build/fakerFG.dll" "$GAME_DIR/dxgi.dll"
cp -f "$DF/build/fakerFG.dll" "$GAME_DIR/nvngx_dlssg.dll"
cp -f "$DF/build/xess_mfg_producer.dll" "$GAME_DIR/xess_mfg_producer.dll"
cp -f "$DF/fakerFG.full.ini" "$GAME_DIR/fakerFG.ini"
say "deployed fakerFG.dll (dxgi.dll + nvngx_dlssg.dll aliases), producer, fakerFG.ini"

# --- consumer + scripts ----------------------------------------------------
cp -f "$DF/build/dynamic_frame.exe" "$DF_TEST/dynamic_frame.exe"
cp -f "$DF/build/dynamic_frame_ui.exe" "$DF_TEST/dynamic_frame_ui.exe"
# The consumer loads libxess_fg.dll from ITS OWN directory (include/xefg_dyn.h:
# <exe>\fakerFG\, then <exe>\, then the plain name), and df_test\ is that directory.
# The game's copy is the same file; keeping one next to the consumer removes a
# load-order failure that would look like "XeFG not available".
for dll in libxess_fg.dll libxell.dll; do
    if [ -f "$GAME_DIR/$dll" ]; then cp -f "$GAME_DIR/$dll" "$DF_TEST/$dll"; fi
done
# --mfg-model=port looks for <exe>\xefg_programs; keep2x does not need it.
if [ -d "$DF/build/xefg_programs" ]; then
    rm -rf "$DF_TEST/xefg_programs"; cp -r "$DF/build/xefg_programs" "$DF_TEST/"
elif [ -d "$GAME_DIR/xefg_programs" ]; then
    rm -rf "$DF_TEST/xefg_programs"; cp -r "$GAME_DIR/xefg_programs" "$DF_TEST/"
fi
for f in "$HERE"/df_*.bat "$HERE"/df_*.ps1 "$HERE"/README_DF_TEST.md; do
    [ -f "$f" ] || continue
    # cmd.exe wants CRLF; the repo copies are LF (only the .bat/.ps1 need it).
    # PowerShell 5.1 reads a BOM-less .ps1 as ANSI, which mangles the UTF-8 comments -
    # write the .ps1 with a UTF-8 BOM so the Chinese comments cannot break parsing.
    case "$f" in
        *.bat) sed 's/$/\r/' "$f" > "$DF_TEST/$(basename "$f")" ;;
        *.ps1) { printf '\xef\xbb\xbf'; sed 's/$/\r/' "$f"; } > "$DF_TEST/$(basename "$f")" ;;
        *)     cp -f "$f" "$DF_TEST/$(basename "$f")" ;;
    esac
done
mkdir -p "$DF_TEST/logs"
say "deployed consumer + $(ls "$HERE"/df_*.bat | wc -l) scripts -> $DF_TEST"

# --- verify ----------------------------------------------------------------
h() { md5sum "$1" | cut -d' ' -f1; }
A="$(h "$GAME_DIR/fakerFG.dll")"
for f in dxgi.dll nvngx_dlssg.dll; do
    [ "$(h "$GAME_DIR/$f")" = "$A" ] || die "$f != fakerFG.dll after copy"
done
grep -qi '^Flavor=dynamic_frame' "$GAME_DIR/fakerFG.ini" || die "fakerFG.ini lost the Flavor line"
say "verified: three aliases identical, Flavor=dynamic_frame"
say "next: start CP2077, load a save, run df_00_preflight.bat"

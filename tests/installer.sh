#!/usr/bin/env bash
# Exercise the release scripts without a game, Wine, or a compiled DLL.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
export HOME="$tmp/home"
game="$tmp/Steam Library/steamapps/common/ShadowOfWar/x64"
reg="$tmp/Steam Library/steamapps/compatdata/356190/pfx/user.reg"
mkdir -p "$game" "$HOME" "$tmp/dist"
cp dist/{install.sh,uninstall.sh,installer-common.sh,ShadowOfWar_TSR.ini} "$tmp/dist/"
cd "$tmp"
touch "$game/ShadowOfWar.exe"
echo mod > dist/winhttp.dll
run() { bash "dist/$1.sh" --game-dir "$game" "${@:2}"; }
refuse() {
    if run "$@" 2>/dev/null; then
        echo "Unexpected success: $*" >&2
        exit 1
    fi
}

# Neither script may mistake a different mod for this one.
echo other > "$game/winhttp.dll"
refuse install
refuse uninstall
grep -qx other "$game/winhttp.dll"
mkdir "$tmp/unrelated"
touch "$tmp/unrelated/keep"
echo "$tmp/unrelated" > "$game/ShadowOfWar_TSR.backup_path"
refuse uninstall --force
test -f "$tmp/unrelated/keep"
grep -qx other "$game/winhttp.dll"
rm "$game/ShadowOfWar_TSR.backup_path" "$game/winhttp.dll"

# Missing prefix: print the manual fallback. Don't remove a replacement DLL.
run install > install.log 2>&1
grep -q WINEDLLOVERRIDES install.log
echo replacement > "$game/winhttp.dll"
refuse uninstall --force
grep -qx replacement "$game/winhttp.dll"
cp dist/winhttp.dll "$game/winhttp.dll"
run uninstall
test ! -e "$game/winhttp.dll"
test ! -e "$game/ShadowOfWar_TSR.ini"

# Repeat install and upgrade must keep the original files and override.
mkdir -p "$(dirname "$reg")"
cat > "$reg" <<'REG'
WINE REGISTRY Version 2
[Software\\Wine\\DllOverrides] 123
"winhttp"="builtin"
"other"="native"
REG
cp "$reg" original.reg
echo other > "$game/winhttp.dll"
echo original > "$game/ShadowOfWar_TSR.ini"
run install --force
grep -Fxq '"winhttp"="native,builtin"' "$reg"
echo custom > "$game/ShadowOfWar_TSR.ini"
run install
grep -qx custom "$game/ShadowOfWar_TSR.ini"
echo updated > dist/winhttp.dll
run install
grep -qx custom "$game/ShadowOfWar_TSR.ini"
run install --force
cmp dist/winhttp.dll "$game/winhttp.dll"
run uninstall
grep -qx other "$game/winhttp.dll"
grep -qx original "$game/ShadowOfWar_TSR.ini"
cmp original.reg "$reg"

# Respect later override changes, and reject tampered backup files.
run install --force
echo damaged > "$game/.sow_tsr_state/orig-winhttp.dll"
refuse uninstall --force
cmp dist/winhttp.dll "$game/winhttp.dll"
echo other > "$game/.sow_tsr_state/orig-winhttp.dll"
sed -i 's/native,builtin/disabled/' "$reg"
refuse install
run uninstall
grep -Fxq '"winhttp"="disabled"' "$reg"
echo 'Installer tests passed.'

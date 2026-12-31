#!/usr/bin/env bash
set -euo pipefail

DIST="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
usage() {
    cat <<'EOF'
Usage: uninstall.sh [--game-dir DIR] [--force]

Removes ShadowOfWar_TSR from Shadow of War's x64 folder and restores any
backed-up winhttp.dll / ShadowOfWar_TSR.ini and the original winhttp override.
EOF
}

source "$DIST/installer-common.sh"

if [[ ! -e "$STATE" && ! -L "$STATE" ]]; then
    if legacy_state_present; then
        die "Refusing untrusted legacy install state (ShadowOfWar_TSR.backup_path or .sow_tsr_backup_*). Nothing was removed; restore/clean it manually."
    fi
    die "ShadowOfWar_TSR managed install state was not found in $GAME_DIR. Nothing was removed."
fi
validate_state

W_DST="$GAME_DIR/winhttp.dll"
I_DST="$GAME_DIR/ShadowOfWar_TSR.ini"
LOG_PATH="$GAME_DIR/ShadowOfWar_TSR.log"

# Preflight every file before touching anything.
if [[ -L "$W_DST" ]]; then
    die "Refusing to touch symlink: $W_DST"
fi
if [[ -e "$W_DST" ]]; then
    [[ -f "$W_DST" ]] || die "Refusing non-regular file: $W_DST"
    [[ "$(sha256_file "$W_DST")" == "$S_WINHTTP_SHA" ]] || die "winhttp.dll is not the managed install (modified or unrelated); refusing to remove or replace it."
fi

if [[ "$S_INI_MODE" != kept ]]; then
    if [[ -L "$I_DST" ]]; then
        die "Refusing to touch symlink: $I_DST"
    fi
    if [[ -e "$I_DST" ]]; then
        [[ -f "$I_DST" ]] || die "Refusing non-regular file: $I_DST"
        if [[ "$(sha256_file "$I_DST")" != "$S_INI_SHA" && "$FORCE" -ne 1 ]]; then
            die "ShadowOfWar_TSR.ini was modified after install; refusing to remove/replace it without --force."
        fi
    fi
fi

REG_EXISTS=0
if [[ "$S_OVERRIDE_OWNED" -eq 1 ]]; then
    if [[ -L "$S_PREFIX_REG" ]]; then
        die "Refusing unsafe Proton registry symlink: $S_PREFIX_REG"
    fi
    if [[ -e "$S_PREFIX_REG" ]]; then
        [[ -f "$S_PREFIX_REG" ]] || die "Refusing non-regular Proton registry path: $S_PREFIX_REG"
        command -v python3 >/dev/null 2>&1 || die "python3 is required to restore the Proton prefix registry ($S_PREFIX_REG)."
        REG_EXISTS=1
    fi
fi

if [[ "$REG_EXISTS" -eq 1 ]]; then
    python3 - "$S_PREFIX_REG" "$S_OVERRIDE_ORIGINAL" <<'PY'
import os, re, stat, sys, tempfile

reg_path, original = sys.argv[1], sys.argv[2]
try:
    st = os.lstat(reg_path)
except OSError as exc:
    sys.stderr.write(f"Cannot stat {reg_path}: {exc}\n")
    sys.exit(1)
if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
    sys.stderr.write(f"Refusing unsafe registry path: {reg_path}\n")
    sys.exit(1)
if not reg_path.endswith('/compatdata/356190/pfx/user.reg'):
    sys.stderr.write(f"Refusing unexpected registry path: {reg_path}\n")
    sys.exit(1)

with open(reg_path, encoding='utf-8') as fh:
    old_text = fh.read()
lines = old_text.splitlines()
sec_name = 'Software\\\\Wine\\\\DllOverrides'
owned = '"winhttp"="native,builtin"'
out = []
sec = None
matches = []

for line in lines:
    m = re.match(r'^\[(.*?)\](?:\s+\d+)?\s*$', line)
    if m:
        sec = m.group(1)
    if sec == sec_name and line.strip().split('=', 1)[0].strip() == '"winhttp"':
        matches.append(line.strip())

if not matches:
    sys.stderr.write("Wine override no longer present; leaving registry unchanged.\n")
    sys.exit(0)
if any(value != owned for value in matches):
    sys.stderr.write("Wine override was changed by something else; leaving registry unchanged.\n")
    sys.exit(0)

sec = None
replaced = False
for line in lines:
    m = re.match(r'^\[(.*?)\](?:\s+\d+)?\s*$', line)
    if m:
        sec = m.group(1)
    if sec == sec_name and line.strip().split('=', 1)[0].strip() == '"winhttp"':
        if original != '__ABSENT__' and not replaced:
            out.append(original)
            replaced = True
        continue
    out.append(line)

new_text = '\n'.join(out) + '\n'
if new_text != old_text:
    directory = os.path.dirname(reg_path)
    fd, tmp_path = tempfile.mkstemp(prefix='.user.reg.sow.', dir=directory)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as fh:
            fh.write(new_text)
        os.chmod(tmp_path, stat.S_IMODE(st.st_mode))
        os.replace(tmp_path, reg_path)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise
print("Wine DLL override restored." if original != '__ABSENT__' else "Wine DLL override removed.")
PY
elif [[ "$S_OVERRIDE_OWNED" -eq 1 ]]; then
    echo "Warning: Proton prefix registry not found; no Wine override to restore." >&2
fi

if [[ "$S_HAD_WINHTTP" -eq 1 ]]; then
    install_file_atomic "$STATE/orig-winhttp.dll" "$W_DST"
elif [[ -e "$W_DST" ]]; then
    rm -f -- "$W_DST"
fi

case "$S_INI_MODE" in
    kept)
        if [[ -e "$I_DST" || -L "$I_DST" ]]; then
            echo "Keeping existing ShadowOfWar_TSR.ini (not installed by this tool)."
        fi
        ;;
    created)
        if [[ -e "$I_DST" ]]; then
            rm -f -- "$I_DST"
        fi
        ;;
    replaced)
        install_file_atomic "$STATE/orig-ShadowOfWar_TSR.ini" "$I_DST"
        ;;
esac

if [[ -e "$LOG_PATH" || -L "$LOG_PATH" ]]; then
    if [[ -L "$LOG_PATH" || ! -f "$LOG_PATH" ]]; then
        echo "Warning: not removing non-regular log path: $LOG_PATH" >&2
    else
        rm -f -- "$LOG_PATH"
    fi
fi

rm -f -- "$STATE/manifest" "$STATE/orig-winhttp.dll" "$STATE/orig-ShadowOfWar_TSR.ini"
rmdir -- "$STATE" || die "Could not remove managed state directory: $STATE"

echo "Removed ShadowOfWar_TSR from $GAME_DIR"

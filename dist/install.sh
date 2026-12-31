#!/usr/bin/env bash
set -euo pipefail

DIST="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
usage() {
    cat <<'EOF'
Usage: install.sh [--game-dir DIR] [--force]

Installs ShadowOfWar_TSR (a self-contained winhttp.dll proxy + INI) into
Shadow of War's x64 folder. No OptiScaler or other dependency is required.
EOF
}

source "$DIST/installer-common.sh"

cleanup_temp() {
    if [[ -n "${MANIFEST_TMP:-}" && -f "$MANIFEST_TMP" && ! -L "$MANIFEST_TMP" ]]; then
        rm -f -- "$MANIFEST_TMP"
    fi
    if [[ -n "${STATE_TMP:-}" && -d "$STATE_TMP" && ! -L "$STATE_TMP" ]]; then
        rm -f -- "$STATE_TMP/manifest" "$STATE_TMP/orig-winhttp.dll" \
                "$STATE_TMP/orig-ShadowOfWar_TSR.ini" "$STATE_TMP"/manifest.tmp.* 2>/dev/null || true
        rmdir -- "$STATE_TMP" 2>/dev/null || true
    fi
}

if [[ ! -f "$DIST/winhttp.dll" || ! -f "$DIST/ShadowOfWar_TSR.ini" ]]; then
    die "dist/winhttp.dll or dist/ShadowOfWar_TSR.ini missing; run ./build.sh first."
fi
PREFIX_REG=""
for cand in "${REG_CANDIDATES[@]}"; do
    if [[ -L "$cand" ]]; then
        die "Refusing unsafe Proton registry symlink: $cand"
    elif [[ -e "$cand" ]]; then
        [[ -f "$cand" ]] || die "Refusing non-regular Proton registry path: $cand"
        PREFIX_REG="$cand"
        break
    fi
done

EXISTING_STATE=0
if [[ -e "$STATE" || -L "$STATE" ]]; then
    validate_state
    EXISTING_STATE=1
elif legacy_state_present; then
    die "Refusing untrusted legacy install state (ShadowOfWar_TSR.backup_path or .sow_tsr_backup_*). Back up your files and restore/remove it manually."
fi

W_DST="$GAME_DIR/winhttp.dll"
I_DST="$GAME_DIR/ShadowOfWar_TSR.ini"

if [[ -L "$W_DST" ]]; then
    die "Refusing to replace symlink: $W_DST"
fi
if [[ -e "$W_DST" ]]; then
    [[ -f "$W_DST" ]] || die "Refusing non-regular file: $W_DST"
    if [[ "$EXISTING_STATE" -eq 1 ]]; then
        CUR_W_SHA="$(sha256_file "$W_DST")"
        DIST_W_SHA="$(sha256_file "$DIST/winhttp.dll")"
        if [[ "$CUR_W_SHA" != "$S_WINHTTP_SHA" && "$CUR_W_SHA" != "$DIST_W_SHA" ]]; then
            die "winhttp.dll in the game directory is not the managed install; refusing to replace it."
        fi
    fi
    if [[ "$EXISTING_STATE" -eq 0 && "$FORCE" -ne 1 ]] && ! cmp -s -- "$W_DST" "$DIST/winhttp.dll"; then
        cat >&2 <<EOF
$GAME_DIR/winhttp.dll already exists and is not this mod.
Refusing to overwrite it without --force. Back it up first if it belongs to another mod.
EOF
        exit 1
    fi
fi

if [[ -L "$I_DST" ]]; then
    die "Refusing symlink INI path: $I_DST"
fi
if [[ -e "$I_DST" && ! -f "$I_DST" ]]; then
    die "Refusing non-regular INI path: $I_DST"
fi

TARGET_REG=""
PRESERVE_ORIGINAL=0
if [[ "$EXISTING_STATE" -eq 1 && -n "$S_PREFIX_REG" ]]; then
    if [[ -e "$S_PREFIX_REG" || -L "$S_PREFIX_REG" ]]; then
        TARGET_REG="$S_PREFIX_REG"
        PRESERVE_ORIGINAL=1
    elif [[ -n "$PREFIX_REG" && "$PREFIX_REG" != "$S_PREFIX_REG" ]]; then
        TARGET_REG="$PREFIX_REG"
    else
        TARGET_REG="$S_PREFIX_REG"
        PRESERVE_ORIGINAL=1
    fi
else
    TARGET_REG="$PREFIX_REG"
fi

RUN_REG=0
if [[ -n "$TARGET_REG" && ( -e "$TARGET_REG" || -L "$TARGET_REG" ) ]]; then
    [[ ! -L "$TARGET_REG" ]] || die "Refusing unsafe Proton registry symlink: $TARGET_REG"
    [[ -f "$TARGET_REG" ]] || die "Refusing non-regular Proton registry path: $TARGET_REG"
    command -v python3 >/dev/null 2>&1 || die "python3 is required to update the Proton prefix registry ($TARGET_REG)."
    RUN_REG=1
fi

DIST_W_SHA="$(sha256_file "$DIST/winhttp.dll")"
DIST_I_SHA="$(sha256_file "$DIST/ShadowOfWar_TSR.ini")"

STATE_TMP=""
MANIFEST_TMP=""
trap cleanup_temp EXIT

if [[ "$EXISTING_STATE" -eq 1 ]]; then
    HAD_WINHTTP="$S_HAD_WINHTTP"
    HAD_INI="$S_HAD_INI"
    ORIG_W_SHA="$S_ORIG_WINHTTP_SHA"
    ORIG_I_SHA="$S_ORIG_INI_SHA"
else
    STATE_TMP="$(mktemp -d "$GAME_DIR/.sow_tsr_state.tmp.XXXXXX")"
    HAD_WINHTTP=0
    ORIG_W_SHA=""
    if [[ -e "$W_DST" ]]; then
        HAD_WINHTTP=1
        cp -p -- "$W_DST" "$STATE_TMP/orig-winhttp.dll"
        ORIG_W_SHA="$(sha256_file "$STATE_TMP/orig-winhttp.dll")"
    fi
    HAD_INI=0
    ORIG_I_SHA=""
    if [[ -e "$I_DST" ]]; then
        HAD_INI=1
        cp -p -- "$I_DST" "$STATE_TMP/orig-ShadowOfWar_TSR.ini"
        ORIG_I_SHA="$(sha256_file "$STATE_TMP/orig-ShadowOfWar_TSR.ini")"
    fi
fi

INSTALL_INI=0
if [[ "$EXISTING_STATE" -eq 1 ]]; then
    if [[ "$FORCE" -eq 1 ]]; then
        if [[ "$S_HAD_INI" -eq 1 ]]; then NEW_INI_MODE=replaced; else NEW_INI_MODE=created; fi
        NEW_INI_SHA="$DIST_I_SHA"
        INSTALL_INI=1
    elif [[ -f "$I_DST" ]]; then
        NEW_INI_MODE="$S_INI_MODE"
        NEW_INI_SHA="$S_INI_SHA"
    else
        if [[ "$S_HAD_INI" -eq 1 ]]; then NEW_INI_MODE=replaced; else NEW_INI_MODE=created; fi
        NEW_INI_SHA="$DIST_I_SHA"
        INSTALL_INI=1
    fi
else
    if [[ "$FORCE" -eq 1 ]]; then
        if [[ "$HAD_INI" -eq 1 ]]; then NEW_INI_MODE=replaced; else NEW_INI_MODE=created; fi
        NEW_INI_SHA="$DIST_I_SHA"
        INSTALL_INI=1
    elif [[ -f "$I_DST" ]]; then
        NEW_INI_MODE=kept
        NEW_INI_SHA="$(sha256_file "$I_DST")"
    else
        NEW_INI_MODE=created
        NEW_INI_SHA="$DIST_I_SHA"
        INSTALL_INI=1
    fi
fi

OVERRIDE_OWNED=0
OVERRIDE_ORIGINAL="__ABSENT__"
FINAL_PREFIX=""

if [[ "$RUN_REG" -eq 1 ]]; then
    if ! CAPTURED_ORIGINAL="$(python3 - "$TARGET_REG" "$PRESERVE_ORIGINAL" <<'PY'
import os, re, stat, sys, tempfile, time

reg_path = sys.argv[1]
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
entry = '"winhttp"="native,builtin"'
out = []
sec = None
hdr_idx = None
found_sec = False
found_key = False
original = None

for line in lines:
    m = re.match(r'^\[(.*?)\](?:\s+\d+)?\s*$', line)
    if m:
        sec = m.group(1)
        if sec == sec_name:
            found_sec = True
            hdr_idx = len(out)
    elif sec == sec_name and line.strip().split('=', 1)[0].strip() == '"winhttp"':
        if original is None:
            original = line.strip()
        if not found_key:
            out.append(entry)
            found_key = True
        continue
    out.append(line)

if sys.argv[2] == '1' and original != entry:
    sys.exit('Wine override changed since installation; refusing to overwrite it.')
if not found_sec:
    out += ['', f'[{sec_name}] {int(time.time())}', entry]
elif not found_key:
    out.insert(hdr_idx + 1, entry)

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

print(original if original is not None else '__ABSENT__')
PY
    )"; then
        die "Failed to update Proton registry; no game files were changed."
    fi
    if [[ "$PRESERVE_ORIGINAL" -eq 1 && "$EXISTING_STATE" -eq 1 && "$S_OVERRIDE_OWNED" -eq 1 && "$TARGET_REG" == "$S_PREFIX_REG" ]]; then
        OVERRIDE_ORIGINAL="$S_OVERRIDE_ORIGINAL"
    else
        OVERRIDE_ORIGINAL="$CAPTURED_ORIGINAL"
    fi
    validate_override_line "$OVERRIDE_ORIGINAL" || die "Unexpected original winhttp override value in $TARGET_REG"
    OVERRIDE_OWNED=1
    FINAL_PREFIX="$TARGET_REG"
elif [[ "$EXISTING_STATE" -eq 1 && "$S_OVERRIDE_OWNED" -eq 1 ]]; then
    OVERRIDE_OWNED=1
    OVERRIDE_ORIGINAL="$S_OVERRIDE_ORIGINAL"
    FINAL_PREFIX="$S_PREFIX_REG"
fi

write_manifest() {
    {
        printf 'version=1\n'
        printf 'had_winhttp=%s\n' "$HAD_WINHTTP"
        printf 'had_ini=%s\n' "$HAD_INI"
        printf 'ini_mode=%s\n' "$NEW_INI_MODE"
        printf 'winhttp_sha256=%s\n' "$DIST_W_SHA"
        printf 'ini_sha256=%s\n' "$NEW_INI_SHA"
        printf 'orig_winhttp_sha256=%s\n' "$ORIG_W_SHA"
        printf 'orig_ini_sha256=%s\n' "$ORIG_I_SHA"
        printf 'prefix_reg=%s\n' "$FINAL_PREFIX"
        printf 'override_original=%s\n' "$OVERRIDE_ORIGINAL"
        printf 'override_owned=%s\n' "$OVERRIDE_OWNED"
    } > "$1"
}

# Keep the original backups even if a subsequent game file copy fails.
if [[ "$EXISTING_STATE" -eq 0 ]]; then
    write_manifest "$STATE_TMP/manifest"
    chmod 600 "$STATE_TMP/manifest"
    mv -T -- "$STATE_TMP" "$STATE"
    STATE_TMP=""
else
    MANIFEST_TMP="$(mktemp "$STATE/manifest.tmp.XXXXXX")"
    write_manifest "$MANIFEST_TMP"
fi

install_file_atomic "$DIST/winhttp.dll" "$W_DST"
if [[ "$INSTALL_INI" -eq 1 ]]; then
    install_file_atomic "$DIST/ShadowOfWar_TSR.ini" "$I_DST"
fi
if [[ -n "$MANIFEST_TMP" ]]; then
    mv -f -- "$MANIFEST_TMP" "$STATE/manifest"
    MANIFEST_TMP=""
fi

if [[ "$NEW_INI_MODE" == kept && "$INSTALL_INI" -eq 0 ]]; then
    echo "Keeping existing ShadowOfWar_TSR.ini (use --force to replace with the default)."
fi

if [[ "$RUN_REG" -eq 1 ]]; then
    echo "Wine DLL override set: $FINAL_PREFIX (winhttp=native,builtin)"
else
    cat >&2 <<'EOF'
WARNING: No Proton prefix user.reg is available, so the Wine DLL override was NOT set.
Add this launch option in Steam for Shadow of War:
  WINEDLLOVERRIDES="winhttp=native,builtin" %command%
EOF
fi

cat <<EOF
Installed into $GAME_DIR:
  winhttp.dll            (self-contained TSR mod)
  ShadowOfWar_TSR.ini    (configuration)
  Managed state/backup: $STATE

In game:
  - Set Anti-Aliasing to TAA.
  - Choose a lower resolution under Display > Scaled Resolution for super resolution.
  - Dynamic Resolution can be enabled; TSR keeps its output-resolution history
    across internal resolution changes.
  - Both HDR and SDR are supported. Hold L3 + R3 for 0.8 s to toggle.

EOF

echo "Runtime log: $GAME_DIR/ShadowOfWar_TSR.log"

# Shared by install.sh and uninstall.sh. The caller defines usage and DIST.
GAME_DIR=""
FORCE=0

die() {
    echo "$*" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --game-dir)
            [[ $# -ge 2 && -n "$2" ]] || die "--game-dir requires a directory"
            GAME_DIR="$2"
            shift 2
            ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

find_game_dir() {
    local candidates=()
    candidates+=("$HOME/.steam/steam/steamapps/common/ShadowOfWar/x64")
    candidates+=("$HOME/.local/share/Steam/steamapps/common/ShadowOfWar/x64")
    local vdf
    for vdf in "$HOME/.steam/steam/steamapps/libraryfolders.vdf" \
               "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" \
               "$HOME/.local/share/Steam/config/libraryfolders.vdf"; do
        [[ -f "$vdf" ]] || continue
        while IFS= read -r p; do
            candidates+=("$p/steamapps/common/ShadowOfWar/x64")
        done < <(sed -n 's/^[[:space:]]*"path"[[:space:]]*"\([^"]*\)".*/\1/p' "$vdf")
    done
    local c
    for c in "${candidates[@]}"; do
        if [[ -f "$c/ShadowOfWar.exe" ]]; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

sha256_file() {
    sha256sum -- "$1" | awk '{print $1}'
}

is_safe_reg_candidate() {
    local p="$1" c
    for c in "${REG_CANDIDATES[@]}"; do
        [[ "$p" == "$c" ]] && return 0
    done
    return 1
}

validate_override_line() {
    local value="$1"
    local re='^"winhttp"[[:space:]]*='
    [[ "$value" == "__ABSENT__" || "$value" =~ $re ]]
}

legacy_state_present() {
    [[ -e "$LEGACY_META" || -L "$LEGACY_META" ]] && return 0
    local arr=()
    shopt -s nullglob
    arr=("$GAME_DIR"/.sow_tsr_backup_*)
    shopt -u nullglob
    (( ${#arr[@]} > 0 ))
}

validate_state() {
    [[ ! -L "$STATE" && -d "$STATE" ]] || die "Refusing corrupt install state: $STATE is not a real directory"
    [[ -f "$STATE/manifest" && ! -L "$STATE/manifest" ]] || die "Refusing corrupt install state: manifest missing or unsafe"

    local entry name
    shopt -s nullglob dotglob
    for entry in "$STATE"/*; do
        name="${entry##*/}"
        case "$name" in
            manifest|orig-winhttp.dll|orig-ShadowOfWar_TSR.ini) ;;
            *) die "Refusing corrupt install state: unexpected entry $name" ;;
        esac
        [[ -f "$entry" && ! -L "$entry" ]] || die "Refusing corrupt install state: unsafe entry $name"
    done
    shopt -u nullglob dotglob

    local -A M=()
    local line key val
    while IFS= read -r line || [[ -n "$line" ]]; do
        [[ "$line" == *=* ]] || die "Refusing corrupt install state: malformed manifest"
        key="${line%%=*}"
        val="${line#*=}"
        case "$key" in
            version|had_winhttp|had_ini|ini_mode|winhttp_sha256|ini_sha256|\
            orig_winhttp_sha256|orig_ini_sha256|prefix_reg|override_original|override_owned) ;;
            *) die "Refusing corrupt install state: unknown field $key" ;;
        esac
        [[ -z "${M[$key]+x}" ]] || die "Refusing corrupt install state: duplicate field $key"
        M[$key]="$val"
    done < "$STATE/manifest"

    for key in version had_winhttp had_ini ini_mode winhttp_sha256 ini_sha256 \
               orig_winhttp_sha256 orig_ini_sha256 prefix_reg override_original override_owned; do
        [[ -n "${M[$key]+x}" ]] || die "Refusing corrupt install state: missing field $key"
    done

    S_VERSION="${M[version]}"
    S_HAD_WINHTTP="${M[had_winhttp]}"
    S_HAD_INI="${M[had_ini]}"
    S_INI_MODE="${M[ini_mode]}"
    S_WINHTTP_SHA="${M[winhttp_sha256]}"
    S_INI_SHA="${M[ini_sha256]}"
    S_ORIG_WINHTTP_SHA="${M[orig_winhttp_sha256]}"
    S_ORIG_INI_SHA="${M[orig_ini_sha256]}"
    S_PREFIX_REG="${M[prefix_reg]}"
    S_OVERRIDE_ORIGINAL="${M[override_original]}"
    S_OVERRIDE_OWNED="${M[override_owned]}"

    local hexre='^[0-9a-f]{64}$'
    [[ "$S_VERSION" == 1 ]] || die "Refusing corrupt install state: unsupported version"
    [[ "$S_HAD_WINHTTP" == 0 || "$S_HAD_WINHTTP" == 1 ]] || die "Refusing corrupt install state: bad had_winhttp"
    [[ "$S_HAD_INI" == 0 || "$S_HAD_INI" == 1 ]] || die "Refusing corrupt install state: bad had_ini"
    [[ "$S_WINHTTP_SHA" =~ $hexre ]] || die "Refusing corrupt install state: bad winhttp hash"
    [[ "$S_INI_SHA" =~ $hexre ]] || die "Refusing corrupt install state: bad ini hash"

    if [[ "$S_HAD_WINHTTP" == 1 ]]; then
        [[ -f "$STATE/orig-winhttp.dll" && ! -L "$STATE/orig-winhttp.dll" ]] || die "Refusing corrupt install state: missing winhttp backup"
        [[ "$S_ORIG_WINHTTP_SHA" =~ $hexre ]] || die "Refusing corrupt install state: bad winhttp backup hash"
        [[ "$(sha256_file "$STATE/orig-winhttp.dll")" == "$S_ORIG_WINHTTP_SHA" ]] || die "Refusing corrupt install state: winhttp backup hash mismatch"
    else
        [[ ! -e "$STATE/orig-winhttp.dll" && ! -L "$STATE/orig-winhttp.dll" ]] || die "Refusing corrupt install state: unexpected winhttp backup"
        [[ -z "$S_ORIG_WINHTTP_SHA" ]] || die "Refusing corrupt install state: unexpected winhttp backup hash"
    fi

    if [[ "$S_HAD_INI" == 1 ]]; then
        [[ -f "$STATE/orig-ShadowOfWar_TSR.ini" && ! -L "$STATE/orig-ShadowOfWar_TSR.ini" ]] || die "Refusing corrupt install state: missing ini backup"
        [[ "$S_ORIG_INI_SHA" =~ $hexre ]] || die "Refusing corrupt install state: bad ini backup hash"
        [[ "$(sha256_file "$STATE/orig-ShadowOfWar_TSR.ini")" == "$S_ORIG_INI_SHA" ]] || die "Refusing corrupt install state: ini backup hash mismatch"
    else
        [[ ! -e "$STATE/orig-ShadowOfWar_TSR.ini" && ! -L "$STATE/orig-ShadowOfWar_TSR.ini" ]] || die "Refusing corrupt install state: unexpected ini backup"
        [[ -z "$S_ORIG_INI_SHA" ]] || die "Refusing corrupt install state: unexpected ini backup hash"
    fi

    [[ "$S_INI_MODE" == kept || "$S_INI_MODE" == created || "$S_INI_MODE" == replaced ]] || die "Refusing corrupt install state: bad ini mode"
    [[ "$S_HAD_INI" == 1 || "$S_INI_MODE" != replaced ]] || die "Refusing corrupt install state: replaced ini without backup"
    [[ "$S_HAD_INI" == 1 || "$S_INI_MODE" != kept ]] || die "Refusing corrupt install state: kept ini without original"
    [[ "$S_HAD_INI" == 0 || "$S_INI_MODE" != created ]] || die "Refusing corrupt install state: created ini with original"

    [[ "$S_OVERRIDE_OWNED" == 0 || "$S_OVERRIDE_OWNED" == 1 ]] || die "Refusing corrupt install state: bad override flag"
    if [[ "$S_OVERRIDE_OWNED" == 1 ]]; then
        [[ -n "$S_PREFIX_REG" ]] || die "Refusing corrupt install state: missing registry path"
        is_safe_reg_candidate "$S_PREFIX_REG" || die "Refusing corrupt install state: unsafe registry path"
        validate_override_line "$S_OVERRIDE_ORIGINAL" || die "Refusing corrupt install state: bad original override"
    else
        [[ -z "$S_PREFIX_REG" ]] || die "Refusing corrupt install state: unexpected registry path"
        [[ "$S_OVERRIDE_ORIGINAL" == "__ABSENT__" ]] || die "Refusing corrupt install state: unexpected original override"
    fi
}

install_file_atomic() {
    local src="$1" dst="$2" tmp
    tmp="$(mktemp "$(dirname -- "$dst")/.sow_tsr_install.XXXXXX")"
    if ! cp -p -- "$src" "$tmp"; then
        rm -f -- "$tmp"
        die "Failed to stage $dst"
    fi
    if [[ -L "$dst" ]]; then
        rm -f -- "$tmp"
        die "Refusing to replace symlink: $dst"
    fi
    mv -f -- "$tmp" "$dst"
}

if [[ -z "$GAME_DIR" ]]; then
    if ! GAME_DIR="$(find_game_dir)"; then
        echo "Could not find ShadowOfWar/x64 automatically. Pass --game-dir." >&2
        exit 1
    fi
fi
if [[ ! -d "$GAME_DIR" ]]; then
    die "Game directory not found: $GAME_DIR"
fi
GAME_DIR="$(cd -- "$GAME_DIR" && pwd -P)"
[[ "$GAME_DIR" != *$'\n'* ]] || die "Game directory path must not contain newlines"

if [[ ! -f "$GAME_DIR/ShadowOfWar.exe" ]]; then
    die "ShadowOfWar.exe not found in: $GAME_DIR"
fi
command -v sha256sum >/dev/null 2>&1 || die "sha256sum is required."

STEAM_APPS="$(dirname -- "$(dirname -- "$(dirname -- "$GAME_DIR")")")"
REG_CANDIDATES=(
    "$STEAM_APPS/compatdata/356190/pfx/user.reg"
    "$HOME/.local/share/Steam/steamapps/compatdata/356190/pfx/user.reg"
    "$HOME/.steam/steam/steamapps/compatdata/356190/pfx/user.reg"
)
STATE="$GAME_DIR/.sow_tsr_state"
LEGACY_META="$GAME_DIR/ShadowOfWar_TSR.backup_path"

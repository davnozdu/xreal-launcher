#!/bin/sh
# scan_apps.sh - builds /usrdata/opt/var/menu.json from what is actually on disk.
#
# Sources, in this order:
#   1. /usrdata/opt/packages/<id>/app.conf   directory entry (metadata in app.conf)
#   2. /usrdata/opt/packages/<id>            bare executable file dropped into packages/
#   3. /usrdata/opt/apps/*                   bare executables (scripts or ELF)
#
# The menu does not scan anything itself: it reads menu.json. Run this before
# showing the menu (trigger.action does), so a newly copied binary appears
# without a reboot.
#
# Metadata per entry: id, name, exec, args, env, kind, dir, ext, source, mtime.
#   source=conf  - described by app.conf
#   source=file  - bare executable, name inferred from the file name
#
# Reserved names never appear in the menu: menu itself, optctl, scan_apps.sh.

OPT=/usrdata/opt
OUT=$OPT/var/menu.json
LIST=$OPT/var/menu.list
TMP=$OUT.tmp
LTMP=$LIST.tmp
PKG=$OPT/packages
APPS=$OPT/apps
LOG=$OPT/var/log/scan.log
SIG=/tmp/scan_apps.sig

# Fast path: skip full rescan when package/app directories and app.conf mtimes are unchanged.
if [ "$1" != "--force" ] && [ -s "$OUT" ] && [ -s "$LIST" ]; then
    cur_sig=$(ls -la "$PKG" "$PKG"/*/app.conf "$APPS" 2>/dev/null)
    if [ -r "$SIG" ] && [ "$cur_sig" = "$(cat "$SIG" 2>/dev/null)" ]; then
        [ -t 1 ] && echo "menu.json: cached -> $OUT"
        cat "$OUT"
        exit 0
    fi
else
    cur_sig=$(ls -la "$PKG" "$PKG"/*/app.conf "$APPS" 2>/dev/null)
fi

esc_var() {
    case "$2" in
        *\\*|*\"*) eval "$1=\$(printf '%s' \"\$2\" | sed 's/\\\\/\\\\\\\\/g; s/\"/\\\\\"/g')" ;;
        *) eval "$1=\$2" ;;
    esac
}

reserved() {
    case "$1" in
        menu|optctl|scan_apps.sh|keytrigger.sh) return 0 ;;
    esac
    return 1
}

: > "$TMP"
: > "$LTMP"
printf '{\n  "generated": "%s",\n  "apps": [\n' "$(date '+%Y-%m-%dT%H:%M:%S')" >> "$TMP"
first=1
count=0

emit() {   # emit id name exec args env kind dir ext source path
    esc_var _id "$1"; esc_var _name "$2"; esc_var _exec "$3"; esc_var _args "$4"
    esc_var _env "$5"; esc_var _kind "$6"; esc_var _dir "$7"; esc_var _ext "$8"
    esc_var _src "$9"; esc_var _path "${10}"
    _mt=""
    [ -e "$_path" ] && _mt=$(date -r "$_path" '+%Y-%m-%dT%H:%M:%S' 2>/dev/null)
    [ $first -eq 1 ] || printf ',\n' >> "$TMP"
    first=0
    printf '    {"id": "%s", "name": "%s", "exec": "%s", "args": "%s", "env": "%s", "kind": "%s", "dir": "%s", "ext": "%s", "source": "%s", "path": "%s", "mtime": "%s"}' \
        "$_id" "$_name" "$_exec" "$_args" "$_env" "$_kind" "$_dir" "$_ext" "$_src" "$_path" "$_mt" >> "$TMP"
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$_id" "$_name" "$_exec" "$_args" "$_env" "$_kind" "$_dir" "$_ext" >> "$LTMP"
    count=$((count + 1))
}

# 1/2. packages: directory with app.conf, or a bare executable
for item in "$PKG"/* "$PKG"/.[!.]*; do
    [ -e "$item" ] || continue
    base=${item##*/}
    reserved "$base" && continue

    if [ -d "$item" ]; then
        conf=$item/app.conf
        [ -f "$conf" ] || continue
        name= exec= args= env= kind= adir= ext=
        while IFS='=' read -r k v; do
            case "$k" in
                ''|\#*) : ;;
                name)  name=$v ;;
                exec)  exec=$v ;;
                args)  args=$v ;;
                env)   env=$v ;;
                kind)  kind=$v ;;
                dir)   adir=$v ;;
                ext)   ext=$v ;;
            esac
        done < "$conf"
        [ -z "$name" ] && name=$base
        [ -z "$exec" ] && exec=$item
        [ -z "$kind" ] && kind=exec
        case "$exec" in
            @*) ;;   # builtin page drawn by the launcher itself
            *) [ -x "$exec" ] || { echo "scan: skip $base - not executable: $exec" >> "$LOG"; continue; } ;;
        esac
        emit "$base" "$name" "$exec" "$args" "$env" "$kind" "$adir" "$ext" "conf" "$exec"
    else
        [ -x "$item" ] || continue
        case "$base" in *.conf|*.json|*.log|*.off) continue ;; esac
        name=$base
        case "$name" in *.sh) name=${name%.sh} ;; esac
        emit "$base" "$name" "$item" "" "" "exec" "" "" "file" "$item"
    fi
done

# 3. bare executables in /usrdata/opt/apps
if [ -d "$APPS" ]; then
    for f in "$APPS"/*; do
        [ -f "$f" ] && [ -x "$f" ] || continue
        base=${f##*/}
        reserved "$base" && continue
        name=$base; case "$name" in *.sh) name=${name%.sh} ;; esac
        emit "$base" "$name" "$f" "" "" "exec" "" "" "file" "$f"
    done
fi

printf '\n  ],\n  "count": %s\n}\n' "$count" >> "$TMP"
mv -f "$TMP" "$OUT"
mv -f "$LTMP" "$LIST"
printf '%s\n' "$cur_sig" > "$SIG"
echo "$(date '+%H:%M:%S') scan: $count app(s)" >> "$LOG"
[ -t 1 ] && echo "menu.json: $count app(s) -> $OUT"
cat "$OUT"

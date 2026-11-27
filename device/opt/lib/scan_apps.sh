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

esc() { printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'; }

mtime() { date -r "$1" '+%Y-%m-%dT%H:%M:%S' 2>/dev/null || echo ""; }

reserved() {
    case "$(basename "$1")" in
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
    _id=$(esc "$1"); _name=$(esc "$2"); _exec=$(esc "$3"); _args=$(esc "$4")
    _env=$(esc "$5"); _kind=$(esc "$6"); _dir=$(esc "$7"); _ext=$(esc "$8")
    _src=$(esc "$9"); _path=$(esc "${10}")
    [ $first -eq 1 ] || printf ',\n' >> "$TMP"
    first=0
    printf '    {"id": "%s", "name": "%s", "exec": "%s", "args": "%s", "env": "%s", "kind": "%s", "dir": "%s", "ext": "%s", "source": "%s", "path": "%s", "mtime": "%s"}' \
        "$_id" "$_name" "$_exec" "$_args" "$_env" "$_kind" "$_dir" "$_ext" "$_src" "$_path" "$(mtime "$_path")" >> "$TMP"
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$_id" "$_name" "$_exec" "$_args" "$_env" "$_kind" "$_dir" "$_ext" >> "$LTMP"
    count=$((count + 1))
}

# 1/2. packages: directory with app.conf, or a bare executable
for item in "$PKG"/* "$PKG"/.[!.]*; do
    [ -e "$item" ] || continue
    base=$(basename "$item")
    reserved "$item" && continue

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
        base=$(basename "$f")
        reserved "$f" && continue
        name=$base; case "$name" in *.sh) name=${name%.sh} ;; esac
        emit "$base" "$name" "$f" "" "" "exec" "" "" "file" "$f"
    done
fi

printf '\n  ],\n  "count": %s\n}\n' "$count" >> "$TMP"
mv -f "$TMP" "$OUT"
mv -f "$LTMP" "$LIST"
echo "$(date '+%H:%M:%S') scan: $count app(s)" >> "$LOG"
[ -t 1 ] && echo "menu.json: $count app(s) -> $OUT"
cat "$OUT"

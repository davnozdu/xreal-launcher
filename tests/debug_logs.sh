#!/bin/bash
# debug_logs.sh - the Debug Logs switch: off = no log anywhere, on = logs in RAM only.
set -e
cd "$(dirname "$0")/.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export USR=$T/usrdata OPT=$T/usrdata/opt TMP_DIR=$T/tmp CORE=$T/core PILOT_OFF=$T/down
mkdir -p $OPT/var/log $USR/iptv $USR/xtorr $TMP_DIR
mkdir -p $USR/log/log_07; echo vendor > $USR/log/log_07/tcpm.log; ln -s $USR/log/log_07 $USR/log/current_log_dir
echo old > $USR/iptv/iptv.log; echo vendor > $CORE; echo early > $TMP_DIR/boot.log
S=device/opt/bin/debug-logs.sh
fail() { echo "FAIL: $*"; exit 1; }
write_all() { for f in $USR/iptv/iptv.log $USR/xtorr/portal-worker.log $OPT/var/htd.log $OPT/var/log/dpgdc.log $TMP_DIR/posed.log $TMP_DIR/xreal-plex/player.log; do echo line >> $f; done; }
bytes() { find "$1" -type f ! -path '*.old*' ! -name debug-logs -exec cat {} + | wc -c | tr -d ' '; }

sh $S early                                              # Pilot runs: its folder is left alone
[ ! -L $USR/log ] && [ -f $USR/log/log_07/tcpm.log ] || fail "took the log folder from a running Pilot"
: > $PILOT_OFF

sh $S apply; write_all                                   # off is the default
[ "$(sh $S status)" = off ] || fail "not off by default"
[ "$(bytes $USR)" = 0 ] && [ "$(bytes $TMP_DIR)" = 0 ] || fail "something was written while off"
[ "$(cat $USR/iptv/iptv.log.old)" = old ] || fail "the old log is lost"
[ "$(cat $CORE)" = /nonexistent/core ] || fail "core dumps still go to the storage"
[ ! -e $USR/ilook ] || fail "made a folder for an app that is not installed"

[ "$(cat $USR/log.old/*/log_07/tcpm.log)" = vendor ] || fail "the vendor's old logs are lost"
rm -rf $USR/log.old

# the next boot: RAM is empty; the vendor's log_createpath.sh runs first, then ours, then the copy
rm -rf $TMP_DIR; mkdir $TMP_DIR
( N=$USR/log/log_08; [ -d $N ] && rm -rf $N; mkdir -p $N; [ -L $USR/log/current_log_dir ] && rm $USR/log/current_log_dir
  ln -s $N $USR/log/current_log_dir ) 2>/dev/null || true
sh $S early
[ -d $USR/log/current_log_dir ] || fail "no folder for the vendor's logs"
echo usb > $USR/log/current_log_dir/tcpm.log
[ "$(cat $TMP_DIR/vendor-log/log_00/tcpm.log)" = usb ] || fail "the vendor's log is not in RAM"
sh $S apply; rm $TMP_DIR/vendor-log/log_00/tcpm.log
[ "$(find $USR/log/ -name 'log_*' | wc -l | tr -d ' ')" = 1 ] || fail "folders pile up"

before=$(find $USR -exec stat -f '%N %m %i' {} + 2>/dev/null || find $USR -exec stat -c '%n %Y %i' {} +)
sleep 1; sh $S apply                                     # every boot: nothing to write any more
after=$(find $USR -exec stat -f '%N %m %i' {} + 2>/dev/null || find $USR -exec stat -c '%n %Y %i' {} +)
[ "$before" = "$after" ] || fail "a second apply writes to the storage"

sh $S on; write_all
[ "$(sh $S status)" = on ] || fail "not on"
[ "$(cat $TMP_DIR/iptv.log $TMP_DIR/xtorr-worker.log $TMP_DIR/htd.log $TMP_DIR/posed.log $OPT/var/log/dpgdc.log | grep -c line)" = 5 ] || fail "logs are missing while on"
[ -L $USR/iptv/iptv.log ] && [ -L $OPT/var/htd.log ] || fail "a log went to the storage while on"

sh $S off; write_all
[ "$(bytes $USR)" = 0 ] && [ "$(bytes $TMP_DIR)" = 0 ] || fail "something was written after switching off"
rm $PILOT_OFF; sh $S early                               # Pilot is switched on again
[ ! -L $USR/log ] && [ -d $USR/log/current_log_dir ] || fail "Pilot did not get its folder back"
echo "debug logs: ok"

#!/bin/sh
# tempstat.sh - what the glasses' temperature did: now, this session and by clock/mode.
V=/usrdata/opt/var
read soc n1 n2 cap limit < /tmp/xreal-temp 2>/dev/null &&
    echo "now: SoC $soc C, board $n1 / $n2 C, limit $limit C, ceiling cap $((cap / 1000)) MHz (0 = none)"
show() { awk -F'\t' -v m="$2" -v f="$3" -v l="$4" -v s="$5" -v x="$6" -v a="$7" -v b="$8" '
    {k=$m "\t" $f; n[k]++; L[k]+=$l; S[k]+=$s; A[k]+=$a; B[k]+=$b; if($x>X[k])X[k]=$x}
    END{print "mode\tMHz\tload%\tSoC avg\tSoC max\tNTC1\tNTC2\tsamples"
        for(k in n) printf "%s\t%.0f\t%.1f\t%d\t%.1f\t%.1f\t%d\n",k,L[k]/n[k],S[k]/n[k],X[k],A[k]/n[k],B[k]/n[k],n[k]}' "$1"; }
[ -s $V/log/temp.tsv ] && { echo "--- since power-on, 10 s samples"; show $V/log/temp.tsv 2 3 4 5 5 6 7; }
[ -s $V/temp-history.tsv ] && { echo "--- saved history, 5 min averages"; show $V/temp-history.tsv 3 4 5 6 7 8 9; }
exit 0

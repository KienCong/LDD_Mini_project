#!/bin/bash
# run_tests.sh - chay toan bo bo test sbpipe, ma thoat 0 khi tat ca dat.
#
#   sudo ./run_tests.sh [--capacity N] [--stress-secs S] [--module path.ko]
#                       [--only "T04 T07 T14"]
#
# Ket qua: logs/results_table.tex (bang cho bao cao), logs/last_run.log (log), logs/dmesg_full.txt (dmesg nguyen ven),
#          logs/dmesg_since_marker.txt (nhat ky lan test), logs/results_rows.tex (bang cho bao cao),
#          logs/platform.txt (thong tin nen tang).
cd "$(dirname "$0")" || exit 2

CAP=4096; SECS=60; MODULE=./sbpipe.ko; ONLY=""
LOGDIR=${LOGDIR:-logs}
while [ $# -gt 0 ]; do
	case $1 in
	--capacity)    CAP=$2; shift 2 ;;
	--stress-secs) SECS=$2; shift 2 ;;
	--module)      MODULE=$2; shift 2 ;;
	--only)        ONLY=$2; shift 2 ;;
	--no-small)    shift ;; # tuong thich voi lenh cu
	-h|--help)     sed -n '2,10p' "$0"; exit 0 ;;
	*) echo "tuy chon khong hop le: $1"; exit 2 ;;
	esac
done

[ "$(id -u)" = 0 ] || { echo "Can chay bang root: sudo $0"; exit 2; }
mkdir -p "$LOGDIR" || exit 2
exec > >(tee "$LOGDIR/last_run.log") 2>&1

if [ "$(nproc)" -lt 2 ] && [ -z "$SB_ALLOW_UP" ]; then
	echo "LOI: chi co 1 CPU - race condition kho xuat hien. Dat SB_ALLOW_UP=1 de bo qua."
	exit 2
fi
[ -x ./test_sbpipe ] || make test_sbpipe >/dev/null || { echo "khong build duoc test_sbpipe"; exit 2; }
[ -f "$MODULE" ] || { echo "khong thay $MODULE (chay 'make' truoc)"; exit 2; }

listing=$(./test_sbpipe list) || exit 2
mapfile -t c_tests < <(awk 'NF {print $1}' <<< "$listing")
read -ra selected <<< "$ONLY"
for id in "${selected[@]}"; do
	if [[ $id != T13 && " ${c_tests[*]} " != *" $id "* ]]; then
		echo "Khong co test $id" >&2
		exit 2
	fi
done

BADPAT='BUG:|WARNING:|Oops|general protection|kernel BUG|KASAN|KCSAN|UBSAN|lockdep|possible (circular|recursive) locking|hung task|blocked for more than|Call Trace|soft lockup|RCU stall'
RUN_ID="$$-$(date +%s)"
MARK="sbpipe-tests[$RUN_ID] BEGIN"
END="sbpipe-tests[$RUN_ID] END"

badlines() { dmesg | awk -v mark="$MARK" 'index($0, mark) {seen=1} seen' | grep -E "$BADPAT"; }
nbad()     { badlines | wc -l; }

tex_esc() { sed -e 's/[&%$#_]/\\&/g' -e 's/</\\textless{}/g' -e 's/>/\\textgreater{}/g' -e 's/{}/{}/g'; }

: > "$LOGDIR/results_rows.tex" || exit 2
NFAIL=0
record() { # id status note
	local note=$3
	printf 'sbpipe-tests[%s] %s %s %s\n' "$RUN_ID" "$1" "$2" "$note" > /dev/kmsg || exit 2
	printf '\\texttt{%s} & %s & %s \\\\\n' "$(echo "$1" | tex_esc)" "$2" "$(echo "$note" | tex_esc)" >> "$LOGDIR/results_rows.tex"
	[ "$2" = PASS ] || NFAIL=$((NFAIL + 1))
	printf '>>> %-10s %-5s %s\n' "$1" "$2" "$3"
}

load_mod() { # capacity
	rmmod sbpipe 2>/dev/null
	insmod "$MODULE" capacity="$1" || return 1
	for _ in $(seq 60); do
		[ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] && return 0
		sleep 0.1
	done
	return 1
}

run_test() { # id timeout
	local id=$1 to=$2 before after out rc note
	before=$(nbad)
	out=$(timeout "$to" ./test_sbpipe "$id" 2>&1); rc=$?
	echo "$out"
	after=$(nbad)
	note=$(echo "$out" | grep -E '^RESULT' | tail -1 | sed 's/^RESULT [^ ]* [A-Z]*: *//')
	if [ $rc -eq 124 ] || [ $rc -ge 128 ]; then
		record "$id" FAIL "TREO hoac bi giet (rc=$rc), qua $to s"
	elif [ $rc -ne 0 ]; then
		record "$id" FAIL "$(echo "$out" | grep -m1 '\[FAIL\]' | sed 's/^ *\[FAIL\] *//')"
	elif [ "$after" -gt "$before" ]; then
		record "$id" FAIL "dmesg co BUG/WARNING/oops trong test nay"
	else
		record "$id" PASS "$note"
	fi
}

want() { [ -z "$ONLY" ] || [[ " $ONLY " == *" $1 "* ]]; }

# ---------------------------------------------------------------- nen tang
{
	echo "ngay      : $(date)"
	echo "kernel    : $(uname -r)"
	echo "kien truc : $(uname -m)"
	echo "so CPU    : $(nproc)"
	echo "gcc       : $(gcc --version | head -1)"
	echo "module    : $MODULE ($(modinfo -F vermagic "$MODULE" 2>/dev/null))"
	echo "capacity  : $CAP"
} | tee "$LOGDIR/platform.txt"

echo "$MARK" > /dev/kmsg || exit 2
echo "marker dmesg: $MARK"
load_mod "$CAP" || { echo "KHONG nap duoc module"; dmesg | tail -20; exit 2; }

# ---------------------------------------------------------------- test C
export SB_STRESS_SECS=$SECS
for id in "${c_tests[@]}"; do
	want "$id" || continue
	case $id in
	T14) run_test "$id" "$((SECS + 120))" ;;
	T15) run_test "$id" 120 ;;
	*)   run_test "$id" 90 ;;
	esac
done

# ---------------------------------------------------------------- T13 rmmod
t13() {
	local ok=1 msg="" i
	load_mod "$CAP" || { record T13 FAIL "khong nap duoc module"; return; }
	exec 7<>/dev/sbpipe0 || { record T13 FAIL "khong mo duoc /dev/sbpipe0"; return; }
	if rmmod sbpipe 2>/dev/null; then ok=0; msg="rmmod THANH CONG khi con file mo"
	else msg="rmmod bi tu choi khi con file mo (refcnt=$(cat /sys/module/sbpipe/refcnt 2>/dev/null))"; fi
	exec 7>&-
	sleep 0.3
	if [ -d /sys/module/sbpipe ]; then
		rmmod sbpipe 2>/dev/null || { ok=0; msg="$msg; rmmod that bai sau khi dong het file"; }
	fi
	sleep 0.7
	[ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ] || { ok=0; msg="$msg; /dev/sbpipe* con ton tai"; }
	[ ! -d /sys/class/sbpipe ]      || { ok=0; msg="$msg; /sys/class/sbpipe con ton tai"; }
	[ ! -d /sys/module/sbpipe ]     || { ok=0; msg="$msg; /sys/module/sbpipe con ton tai"; }
	grep -qw sbpipe /proc/devices   && { ok=0; msg="$msg; sbpipe con trong /proc/devices"; }
	for i in $(seq 5); do
		load_mod "$CAP" || { ok=0; msg="$msg; vong $i: nap module hoac tao node loi"; break; }
		exec 8<>/dev/sbpipe1 || { ok=0; msg="$msg; vong $i: mo node loi"; break; }
		exec 8>&-
		rmmod sbpipe 2>/dev/null || { ok=0; msg="$msg; vong $i: rmmod loi"; break; }
	done
	[ "$ok" = 1 ] && record T13 PASS "$msg; 5 vong nap/mo/dong/go khong de lai gi" || record T13 FAIL "$msg"
}

want T13 && t13

# bang day du cho bao cao LaTeX (tabular, \input mot lan)
{
	echo '\begin{center}\small'
	echo '\begin{tabular}{>{\raggedright\arraybackslash}p{2.3cm} l >{\raggedright\arraybackslash}p{9.6cm}}'
	echo '\toprule'
	echo 'Test & Kết quả & Bằng chứng \\'
	echo '\midrule'
	cat "$LOGDIR/results_rows.tex"
	echo '\bottomrule'
	echo '\end{tabular}'
	echo '\end{center}'
} > "$LOGDIR/results_table.tex"

rmmod sbpipe 2>/dev/null
printf '%s failed=%d\n' "$END" "$NFAIL" > /dev/kmsg || exit 2
dmesg > "$LOGDIR/dmesg_full.txt" || exit 2
awk -v begin="$MARK" -v end="$END" '
	index($0, begin) { capturing = 1 }
	capturing { print }
	capturing && index($0, end) { complete = 1; exit }
	END { if (!complete) exit 1 }
' "$LOGDIR/dmesg_full.txt" > "$LOGDIR/dmesg_since_marker.txt" || {
	echo "Khong thu duoc day du dmesg cua lan test" >&2
	exit 2
}
head -15 "$LOGDIR/dmesg_since_marker.txt" > "$LOGDIR/dmesg_excerpt.txt"

echo
echo "================ TONG KET ================"
echo "Nhat ky: $LOGDIR/dmesg_since_marker.txt"
echo "So test that bai: $NFAIL"
[ "$NFAIL" -eq 0 ] && echo "KET QUA: TAT CA DAT" || echo "KET QUA: CO TEST KHONG DAT"
sync; sleep 0.3
[ "$NFAIL" -eq 0 ]

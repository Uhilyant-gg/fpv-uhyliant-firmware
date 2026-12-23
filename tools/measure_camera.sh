#!/bin/sh
# FPV Uhyliant: what our watchers and the settings writes cost on a real camera (audit 2.1.48, W6, W7). Reads only,
# writes nothing on the camera and changes nothing. On the ground, the video on, «Авто» on the station on:
#
#   ssh root@<camera> 'sh -s' <tools/measure_camera.sh        (60 s; 'sh -s 120' = longer)
#
#   processes  new processes a second on the whole camera, and the part of the CPU that is not idle
#   <script>   CPU of each of our watchers with everything it started, percent of one core
#   settings   how often /etc/waybeam.json was written, and the encoder's fps in the seconds of a write and in the others
S=${1:-60}
VENC=/proc/mi_modules/mi_venc/mi_venc0
OURS="uhnetwatch uhguard uhwbwatch uhlastlog uhkeep uhwg uhssh uhagent waybeam"

stat_line() { awk '/^cpu / { t = 0; for (i = 2; i <= 9; i++) t += $i; idle = $5 + $6 } /^processes/ { p = $2 } END { print p, t, idle }' /proc/stat; }

ticks() {
	# user + system time of the processes whose command line has /<name>, their finished children included
	sum=0
	for dir in /proc/[0-9]*; do
		tr '\0' ' ' 2>/dev/null <"$dir/cmdline" | grep -qE "(^|/)$1( |\$)" || continue
		n=$(sed 's/^.*) //' "$dir/stat" 2>/dev/null | awk '{ print $12 + $13 + $14 + $15 }')
		sum=$((sum + ${n:-0}))
	done
	echo "$sum"
}

fps() {
	awk '!col { for (i = 1; i <= NF; i++) if ($i == "Fps_1s") { col = i; break } ; next } $col ~ /^[0-9.]+$/ { print int($col); exit }' "$VENC" 2>/dev/null
}

changed() { ls -l --full-time /etc/waybeam.json 2>/dev/null || ls -l /etc/waybeam.json; }

for name in $OURS; do eval "a_$name=$(ticks "$name")"; done
set -- $(stat_line)
p0=$1 t0=$2 i0=$3
u0=$(cut -d. -f1 /proc/uptime)
was=$(changed) writes=0 low=- other=-
while [ $(($(cut -d. -f1 /proc/uptime) - u0)) -lt "$S" ]; do
	sleep 1
	now=$(changed) f=$(fps)
	if [ "$now" != "$was" ]; then
		writes=$((writes + 1)) was=$now
		[ -n "$f" ] && { [ "$low" = - ] || [ "$f" -lt "$low" ]; } && low=$f
	elif [ -n "$f" ]; then
		{ [ "$other" = - ] || [ "$f" -lt "$other" ]; } && other=$f
	fi
done
took=$(($(cut -d. -f1 /proc/uptime) - u0))
set -- $(stat_line)
awk -v p=$(($1 - p0)) -v t=$(($2 - t0)) -v i=$(($3 - i0)) -v s=$took 'BEGIN {
	printf "processes: %.1f new a second (this script: about 8 of them), CPU busy %.0f %%, %d s\n", p / s, 100 * (t - i) / (t ? t : 1), s }'
for name in $OURS; do
	eval "a=\$a_$name"
	b=$(ticks "$name")
	awk -v n="$name" -v d=$((b - a)) -v s=$took 'BEGIN { printf "%-11s %.1f %%\n", n, d / s }' # 100 ticks a second
done
echo "settings: waybeam.json written $writes times; lowest fps in the seconds of a write: $low, in the others: $other"

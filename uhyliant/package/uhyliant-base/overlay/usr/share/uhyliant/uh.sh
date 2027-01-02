# FPV Uhyliant: what our camera scripts share (sourced, never run): the stations' «armed» notes, files written whole or
# not at all, the log as it may go to the flash. Its own variables are local; what a function gives back is named in
# its comment (ARMED GROUND LAST NOTE_…). Tests set UH_LIB to this file.

# --- the stations' notes -------------------------------------------------------------------------------------------
# Each station writes «at=<uptime>, armed=1|0|u, station=<ip>» to its own /tmp/uh_station.<id> (id: 6-16 hex digits);
# stations up to 2.1.48 all write the one /tmp/uh_station. One of them flies, another at home does not know («u»): so
# ANY fresh «armed=1» wins, whoever wrote last (audit 2.1.48, F4, F9).
NOTE_FRESH_S=60 # a note says something this long (a station notes every 20 s)
NOTE_HEARD_S=90 # … «1» and «u» this long while that station's agent requests still come: it then notes every 60-80 s only
HEARD_S=15

is_num() { case "$1" in '' | *[!0-9]*) return 1 ;; esac; }

notes() {
	local note id
	# the note files there are ($1 = /tmp/uh_station), one per line
	for note in "$1" "$1".*; do
		[ -f "$note" ] || continue
		id=${note#"$1"}
		if [ -n "$id" ]; then
			id=${id#.}
			case "$id" in *[!0-9a-f]*) continue ;; esac
			[ ${#id} -ge 6 ] && [ ${#id} -le 16 ] || continue
		fi
		echo "$note"
	done
}

notes_look() {
	# $1 = /tmp/uh_station, $2 = now (uptime, s) → NOTE_1 NOTE_0 NOTE_U: when each word was said last (-1 never),
	# NOTE_AT: the newest note
	local note at word k v
	NOTE_1=-1 NOTE_0=-1 NOTE_U=-1 NOTE_AT=-1
	for note in $(notes "$1"); do
		at='' word=''
		while IFS='=' read -r k v; do
			case "$k" in at) at=$v ;; armed) word=$v ;; esac
		done <"$note"
		is_num "$at" && [ "$at" -le "$2" ] || continue # from the future: not this boot's
		[ "$at" -gt $NOTE_AT ] && NOTE_AT=$at
		case "$word" in
		1) [ "$at" -gt $NOTE_1 ] && NOTE_1=$at ;;
		0) [ "$at" -gt $NOTE_0 ] && NOTE_0=$at ;;
		*) [ "$at" -gt $NOTE_U ] && NOTE_U=$at ;;
		esac
	done
	return 0
}

heard_at() {
	# $1 = the notes' folder, $2 = now → HEARD: when a station's agent request came last (the agent notes it), -1 = never
	local k v
	v=''
	[ -f "$1/uhagent.heard" ] && IFS='=' read -r k v <"$1/uhagent.heard"
	v=${v%%[!0-9]*}
	HEARD=-1
	is_num "$v" && [ "$v" -le "$2" ] && HEARD=$v
	return 0
}

armed_now() {
	# $1 = /tmp/uh_station, $2 = now → ARMED: 1 (some station says so now), u, 0 or - (no fresh note);
	# GROUND: 1 when a station that reads the flight controller says «not armed» and none says «armed»
	local hold
	notes_look "$1" "$2"
	hold=$NOTE_FRESH_S
	heard_at "${1%/*}" "$2"
	[ "$HEARD" -ge 0 ] && [ $(($2 - HEARD)) -le $HEARD_S ] && hold=$NOTE_HEARD_S
	ARMED=- GROUND=0
	[ $NOTE_0 -ge 0 ] && [ $(($2 - NOTE_0)) -le $NOTE_FRESH_S ] && ARMED=0 GROUND=1
	[ $NOTE_U -ge 0 ] && [ $(($2 - NOTE_U)) -le $hold ] && ARMED=u
	[ $NOTE_1 -ge 0 ] && [ $(($2 - NOTE_1)) -le $hold ] && ARMED=1 GROUND=0
	return 0
}

armed_last() {
	# $1, $2 as above → LAST: the last word, however old: «1» until somebody said «0» later (notes within a minute of
	# each other are from the same time, and the more careful one counts), - = no note at all
	notes_look "$1" "$2"
	last_word
}

last_word() {
	# LAST from the notes read just now
	LAST=-
	[ $NOTE_0 -ge 0 ] && LAST=0
	[ $NOTE_U -ge 0 ] && [ $NOTE_U -ge $((NOTE_0 - NOTE_FRESH_S)) ] && LAST=u
	[ $NOTE_1 -ge 0 ] && [ $NOTE_1 -ge $((NOTE_0 - NOTE_FRESH_S)) ] && LAST=1
	return 0
}

# --- the flight controller's own word ------------------------------------------------------------------------------
# The agent reads «armed» from the flight controller's data it carries and writes /tmp/uhagent.armed («armed=1|0|u»,
# «at=<uptime>», «fly=1|0») every second. «fly=1»: «armed» cannot be asked on this drone and a pilot holds the controls
# with his channels going out, so it may be flying. Older than FC_FRESH_S, or no file: unknown.
FC_FRESH_S=5

fc_word() {
	# $1 = the agent's note, $2 = now (uptime, s) → FC: 1, 0 or u; FLY: 1, 0 or u (an agent that does not say)
	local k v at word fly
	FC=u FLY=u at='' word='' fly=''
	[ -f "$1" ] || return 0
	while IFS='=' read -r k v; do
		case "$k" in at) at=$v ;; armed) word=$v ;; fly) fly=$v ;; esac
	done <"$1"
	is_num "$at" && [ "$at" -le "$2" ] && [ $(($2 - at)) -le $FC_FRESH_S ] || return 0
	case "$word" in 1 | 0) FC=$word ;; esac
	case "$fly" in 1 | 0) FLY=$fly ;; esac
	return 0
}

# --- in flight? ------------------------------------------------------------------------------------------------------
# The one rule for whatever restarts the camera by itself (uhguard, uhnetwatch, uhwbwatch, uhupgrade).
# The agent reads the controller only while a station asks for its data, so seconds after the link is lost in the air its
# word is «u»; it may also die. So what was said last is remembered in uh.armed beside the notes, «<word> <uptime>»:
#   1  armed: the controller's word; a station's (uptime -1); or the camera started with uhwg's mark of a flight
#   f  «armed» cannot be asked and a pilot held the controls (the agent's fly=1)
#   0  the controller: not armed
#   g  on the ground by somebody else: a station said «not armed», or that pilot let the controls go
#   -  nothing yet
# «1» and «f» stand until somebody says otherwise later: no time limit, because no time says that a drone has landed. The
# file is in RAM: after a restart only uhwg's mark tells of the flight. Never «1» or «f» = the camera heals itself as ever.
# «fly=1» stays for ever when the pilot's station dies, on the ground too, so it does not count after the controller's own
# «not armed», unless a station was still there HEARD_S after that word (the controller fell silent, the flight went on).
# NOT seen: a drone armed by its own radio after that word, while no station asks. So a restart also asks restart_ok.

held_put() {
	# FC_HELD, SAID, SAID_AT ← $1 $2. Written over the old line, never into an emptied file: with /tmp full a new page cannot be
	# had, and the word would be lost. No process: the watchers do this at every look. A shorter line leaves the end of
	# the old one below it; only the first line counts.
	SAID=$1 SAID_AT=$2 FC_KEPT="$1 $2"
	{ echo "$1 $2" 1<>"$FC_HELD"; } 2>/dev/null
	return 0
}

fc_seen() {
	# $1 = the notes' folder (/tmp), $2 = now → FC and FLY as fc_word, but FLY=0 when it does not count (above); PILOT: as said;
	# SAID SAID_AT: what was said last. Starts no process: the watchers ask at every look, because the controller's word is
	# there only until the link is lost.
	fc_word "$1/uhagent.armed" "$2"
	PILOT=$FLY
	FC_HELD=$1/uh.armed SAID='' SAID_AT=''
	[ -f "$FC_HELD" ] && read -r SAID SAID_AT <"$FC_HELD"
	if [ -z "$SAID_AT" ]; then
		# the first look makes the file, while /tmp has room. Not written: this process still knows (FC_KEPT)
		SAID=${FC_KEPT%% *} SAID_AT=${FC_KEPT#* }
		held_put "${SAID:--}" "${SAID_AT:--1}"
	fi
	is_num "$SAID_AT" || SAID_AT=-1
	case "$FC$FLY" in
	1* | 0*) held_put "$FC" "$2" ;;
	u1)
		heard_at "$1" "$2"
		if [ "$SAID" = 0 ] && [ "$HEARD" -le $((SAID_AT + HEARD_S)) ]; then
			FLY=0
		elif [ "$SAID" != 1 ]; then
			held_put f "$2"
		fi
		;;
	u0)
		# let go: said by a station that is there. Else it is another agent, started without the controls
		[ "$SAID" = f ] || return 0
		heard_at "$1" "$2"
		[ "$HEARD" -lt 0 ] || [ $(($2 - HEARD)) -gt $HEARD_S ] || held_put g "$2"
		;;
	esac
	return 0
}

in_flight() {
	# $1 = /tmp/uh_station, $2 = now, $3 = uhwg's mark (armed, and nobody has said «disarmed» since, also before this
	# start) → 0 = in flight, or may be. Also what armed_now, last_word and fc_seen give, and UNSURE=1: a station says now
	# that it does not know, and none knows better.
	armed_now "$1" "$2"
	last_word
	fc_seen "${1%/*}" "$2"
	UNSURE=''
	[ "$ARMED$GROUND$FC" != u0u ] || UNSURE=1
	[ "$FC" != 1 ] || return 0
	if [ "$LAST" = 1 ] && [ "$SAID" != 1 ]; then
		# said before the «not armed»: true while it is fresh, but not remembered
		case "$SAID" in 0 | g) [ "$NOTE_1" -le "$SAID_AT" ] ;; *) false ;; esac || held_put 1 -1
	fi
	[ "$ARMED" != 1 ] || return 0
	[ "$FLY" != 1 ] || return 0
	[ "$FC" != 0 ] || return 1
	if [ $GROUND = 1 ] || [ "$LAST" = 0 ]; then
		case "$SAID" in
		1 | f) [ "$NOTE_0" -lt "$SAID_AT" ] || held_put g "$2" ;;
		-) [ $GROUND = 0 ] || held_put g "$2" ;;
		esac
	fi
	# uhwg takes its mark off after a while; this start remembers it until somebody says «not armed»
	[ "$SAID" != - ] || [ ! -e "$3" ] || held_put 1 "$2"
	[ "$SAID" = 1 ] || [ "$SAID" = f ]
}

# --- the flight controller asked by a script ---------------------------------------------------------------------------
FC_ASK_S=60 # a watcher that got no «not armed» asks again after this long
# FC_FOUND = /tmp/uhfc.state, the controller this start found: its port and protocol (S00uhfc); DEV = /dev.

fc_kind() { sed -n 's/^protocol=//p' "$FC_FOUND" 2>/dev/null | head -n 1; }

fc_can() { case "$(fc_kind)" in MSP | MAVLink) ;; *) return 1 ;; esac; } # a controller that can say «armed» was found

# «<port> <protocol>» of the saved controller that was silent at the start (powered later, or never): the scan left its port
# open at its speed («waiting=», uhagent.c). It may be asked; its silence says nothing, a found one's does.
fc_waits() { sed -n 's/^waiting=\([^ ]*\) [0-9]* \(MSP\|MAVLink\).*/\1 \2/p' "$FC_FOUND" 2>/dev/null | head -n 1; }

bytes_of() { echo "$1" | sed 's/../ 0x&/g'; }

fc_msp() { # hex of the wire → 1 or 0: the last whole answer to MSP_STATUS. ARM is the first bit of its flags.
	sed 's/244d3e/\
/g' | grep '^..65' | while read -r f_hex; do
		# shellcheck disable=SC2046
		set -- $(bytes_of "$f_hex")
		f_left=$(($1 + 2)) f_sum=0 f_word=$9
		[ $f_left -ge 12 ] && [ $# -gt $f_left ] || continue
		while [ $f_left -gt 0 ]; do
			f_sum=$((f_sum ^ $1)) f_left=$((f_left - 1))
			shift
		done
		[ $f_sum != $(($1)) ] || echo $((f_word & 1))
	done | tail -n 1
}

fc_mav() { # hex of the wire → 1 or 0: the HEARTBEATs of a vehicle (autopilot 8 = none); one «armed» is enough
	grep -oE 'fd09.{10}000000.{16}03.{4}|fe09.{6}00.{16}03.{4}' | while read -r f_hex; do
		# shellcheck disable=SC2046
		set -- $(bytes_of "${f_hex#??}")
		f_crc=65535
		while [ $# -gt 0 ]; do
			f_word=$1
			[ $# != 2 ] || f_word=50 # after the last byte the message's own number; then the sum itself
			[ $# != 6 ] || f_auto=$(($1))
			[ $# != 5 ] || f_mode=$(($1))
			f_word=$(((f_word ^ f_crc) & 255))
			f_word=$(((f_word ^ f_word << 4) & 255))
			f_crc=$(((f_crc >> 8 ^ f_word << 8 ^ f_word << 3 ^ f_word >> 4) & 65535))
			[ $# != 2 ] || { [ $f_crc = $(($1 | $2 << 8)) ] && [ $f_auto != 8 ] && echo $((f_mode >> 7)); break; }
			shift
		done
	done | sort | tail -n 1
}

# The flight controller asked by a script, when nobody else says how it is: 1, 0 or nothing (no answer). Its port and
# speed are those the start has found and holds open (S00uhfc); the agent reads the port only while a station wants the data. MSP: one
# question that changes nothing. MAVLink: its heartbeat comes by itself, nothing is sent. What has lain in the port since
# somebody read it last is thrown away first: it may be a «not armed» from before the take-off. Always in $( ): a watcher is a
# session's leader, and a serial port opened by it would become its terminal, closed for the agent too when it ends.
fc_ask() {
	q_kind=$(fc_kind)
	q_port=$(sed -n 's/^port=//p' "$FC_FOUND" 2>/dev/null | head -n 1)
	if ! fc_can; then
		q_port=$(fc_waits)
		[ -n "$q_port" ] || return 0
		q_kind=${q_port#* } q_port=${q_port% *}
	fi
	q_port=${DEV:-/dev}/${q_port##*/}
	[ -e "$q_port" ] || return 0
	for q_try in 1 2 3; do
		timeout 1 cat "$q_port" >/dev/null 2>&1
		if [ "$q_kind" = MSP ]; then
			printf '$M<\000\145\145' >>"$q_port"
			q_said=$(timeout 1 cat "$q_port" 2>/dev/null | head -c 16384 | xxd -p | tr -d '\n' | fc_msp)
		else
			q_said=$(timeout 3 cat "$q_port" 2>/dev/null | head -c 16384 | xxd -p | tr -d '\n' | fc_mav)
		fi
		[ -z "$q_said" ] || break
	done
	echo "$q_said"
}

air_now() {
	# $1 $2 $3 as in_flight → AIR: 1 = in flight, or may be; 0 = «not armed», said now; u = nobody knows. The one rule before
	# a restart and before an update. A station's «0» may be a minute old, from before the take-off, and what in_flight
	# remembers may be long over: so a controller that was found is asked, and only its own «not armed» counts, from the
	# agent (FC=0) or from fc_ask. Its silence leaves AIR as it was. No controller, or one that cannot say it (CRSF):
	# in_flight and the stations; one that was silent at the start (fc_waits) is asked too, and silent again it is as none.
	# Not asked while a station is there: the agent reads the same port then, its word counts (AIR_BUSY=1; FC_ANYWAY=1 asks
	# all the same, but never while the pilot of a station that is there holds the controls: his commands go over that port).
	# Not asked again for FC_ASK_S.
	AIR=1 AIR_BUSY=
	if in_flight "$1" "$2" "$3"; then
		[ "$FC" != 1 ] && [ "$ARMED" != 1 ] || return 0
	elif [ "$FC" = 0 ]; then
		AIR=0
		return 0
	else
		AIR=u
	fi
	FC_FOUND=${FC_FOUND:-${1%/*}/uhfc.state}
	if ! fc_can; then
		# SAID=0: it has answered the agent before, but where it is this start does not know
		[ $AIR = 1 ] || [ $GROUND = 0 ] || [ "$SAID" = 0 ] || AIR=0
		[ -n "$(fc_waits)" ] || return 0
	fi
	heard_at "${1%/*}" "$2"
	if { [ -z "$FC_ANYWAY" ] || [ "$PILOT" = 1 ]; } && [ "$HEARD" -ge 0 ] && [ $(($2 - HEARD)) -le $HEARD_S ]; then
		! fc_can || AIR_BUSY=1
		return 0
	fi
	[ "$2" -ge "${FC_ASK_AT:-0}" ] || return 0
	FC_ASK_AT=$(($2 + FC_ASK_S))
	case "$(fc_ask)" in
	0) AIR=0 && held_put 0 "$2" ;;
	1) AIR=1 && held_put 1 "$2" ;;
	esac
}

restart_ok() {
	# $1 $2 $3 as in_flight: right before a watcher restarts the camera → 0 = go on
	air_now "$1" "$2" "$3"
	case "$AIR" in 0) return 0 ;; 1) return 1 ;; esac
	! fc_can && [ "$SAID" != 0 ]
}

let_back() {
	# $1 = the agent's folder, then the names (10 hex digits) of the stations a script has just let in: a «gone=<name>»
	# the agent has not read yet is from before that, so it goes. The files' times are not asked: the clock may be set back.
	local dir n
	dir=$1
	shift
	for n in "$@"; do rm -f "$dir/gone-$n"; done
	return 0
}

updating() {
	# a firmware update runs (sysupgrade, or uhupgrade with its lock): it restarts the camera itself
	local upg
	pidof sysupgrade >/dev/null 2>&1 && return 0
	upg=$(cat "${UHU_LOCK:-/tmp/uhupgrade.lock}/pid" 2>/dev/null)
	is_num "$upg" && kill -0 "$upg" 2>/dev/null
}

updating_now() {
	# … and it is at work: not one that only waits for the drone to land (uhupgrade keeps «held» in its lock meanwhile).
	# For what the watchers mend without a restart. A restart of the camera asks `updating`: the update goes on the
	# moment the drone is down, and must not be cut there.
	updating && [ ! -e "${UHU_LOCK:-/tmp/uhupgrade.lock}/held" ]
}

# --- files on the flash --------------------------------------------------------------------------------------------
keep() {
	# stdin (text) → file $1 (mode $2): whole or not at all. Written beside it, read back, then moved over it, so a power
	# cut or a full partition leaves the old file. 1 = not written.
	local kept
	kept=$(cat && echo x) || return 1
	if (umask 077 && printf '%s' "${kept%x}" >"$1.new") 2>/dev/null &&
		[ "$(cat "$1.new" 2>/dev/null && echo x)" = "$kept" ] && chmod "${2:-644}" "$1.new" && mv "$1.new" "$1"; then
		return 0
	fi
	rm -f "$1.new"
	return 1
}

flash_free_kb() {
	# the room left where $1 is, KB (nothing when it cannot be told)
	df -kP "$1" 2>/dev/null | awk 'NR > 1 && $4 ~ /^[0-9]+$/ { n = $4 } END { if (n != "") print n }'
}

# --- the log as it may go to the flash: no address, no key or its print ---------------------------------------------
mask() {
	sed -E -e 's/[0-9]{1,3}([.][0-9]{1,3}){3}/x.x.x.x/g' \
		-e 's/[0-9A-Fa-f:]*::[0-9A-Fa-f:]*/x::x/g' \
		-e 's/([0-9A-Fa-f]{1,4}:){4,7}[0-9A-Fa-f]{1,4}/x:x/g' \
		-e 's/(SHA256|MD5):[^ ]+/\1:x/g' \
		-e 's#[A-Za-z0-9+/]{43}=#key#g'
}

log_text() { logread 2>/dev/null | tail -n 200 | mask | tail -c 16384; }

tape_text() { tail -n 30 "${1:-/tmp/uhtape}" 2>/dev/null | tail -c 4096; } # the agent's numbers, every 10 s

log_file() {
	# $1 = the boot's id, $2 = uptime, $3 = log text, $4 = the numbers → the copy's text
	echo "# boot $1 uptime $2 s"
	printf '%s\n' "$3"
	[ -z "$4" ] || printf '# tape\n%s\n' "$4"
}

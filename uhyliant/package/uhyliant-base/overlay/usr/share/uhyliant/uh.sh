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

armed_now() {
	# $1 = /tmp/uh_station, $2 = now → ARMED: 1 (some station says so now), u, 0 or - (no fresh note);
	# GROUND: 1 when a station that reads the flight controller says «not armed» and none says «armed»
	local hold heard k
	notes_look "$1" "$2"
	hold=$NOTE_FRESH_S
	heard=''
	[ -f "${1%/*}/uhagent.heard" ] && IFS='=' read -r k heard <"${1%/*}/uhagent.heard"
	heard=${heard%%[!0-9]*}
	is_num "$heard" && [ "$heard" -le "$2" ] && [ $(($2 - heard)) -le $HEARD_S ] && hold=$NOTE_HEARD_S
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
# word is «u»; it may also die. So the last clear word is remembered in uh.armed beside the notes: «1 <uptime>» or
# «0 <uptime>» (the controller's), «1 -1» (a station's «armed»). «Armed» stands until the controller itself, or a station
# that reads it, says «not armed» later: no time limit, because no time says that a drone has landed. It is in RAM: a
# camera switched off and on starts without it. Never said «armed» = the camera heals itself as ever.

fc_seen() {
	# $1 = the notes' folder (/tmp), $2 = now → FC and FLY as fc_word; a clear word is remembered. Starts no process:
	# the watchers ask at every look, because the word is there only until the link is lost.
	fc_word "$1/uhagent.armed" "$2"
	case "$FC" in 1 | 0) echo "$FC $2" >"$1/uh.armed" ;; esac
	return 0
}

in_flight() {
	# $1 = /tmp/uh_station, $2 = now, $3 = uhwg's mark (armed, and nobody has said «disarmed» since, also before this
	# start) → 0 = in flight, or may be. Also what armed_now, last_word and fc_seen give, and UNSURE=1: a station says now
	# that it does not know, and none knows better.
	local held word at
	held=${1%/*}/uh.armed word='' at=-1
	armed_now "$1" "$2"
	last_word
	fc_seen "${1%/*}" "$2"
	UNSURE=''
	[ "$ARMED$GROUND$FC" != u0u ] || UNSURE=1
	[ "$FC" != 1 ] || return 0
	if [ -f "$held" ]; then
		at=''
		read -r word at <"$held"
		[ -n "$at" ] || return 0 # another watcher writes it this very moment
		is_num "$at" || at=-1
	fi
	if [ "$ARMED" = 1 ]; then
		# said before the controller's «not armed»: true while it is fresh, but not remembered
		[ "$word" = 1 ] || { [ "$word" = 0 ] && [ "$NOTE_1" -le "$at" ]; } || echo "1 -1" >"$held"
		return 0
	fi
	[ "$FLY" != 1 ] || return 0
	[ "$FC" != 0 ] || return 1
	if [ $GROUND = 1 ] && { [ "$word" != 1 ] || [ "$NOTE_0" -ge "$at" ]; }; then
		[ "$word" != 1 ] || rm -f "$held"
		return 1
	fi
	if [ "$LAST" = 1 ] && [ "$word" != 1 ]; then
		[ "$word" = 0 ] && [ "$NOTE_1" -le "$at" ] || { echo "1 -1" >"$held"; word=1; }
	elif [ "$LAST" = 0 ] && [ "$word" = 1 ] && [ "$NOTE_0" -ge "$at" ]; then
		rm -f "$held"
		word=''
	fi
	[ "$word" = 1 ] || [ -e "$3" ]
}

updating() {
	# a firmware update runs (sysupgrade, or uhupgrade with its lock): it restarts the camera itself
	local upg
	pidof sysupgrade >/dev/null 2>&1 && return 0
	upg=$(cat "${UHU_LOCK:-/tmp/uhupgrade.lock}/pid" 2>/dev/null)
	is_num "$upg" && kill -0 "$upg" 2>/dev/null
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

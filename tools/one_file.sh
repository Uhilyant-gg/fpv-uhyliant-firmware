#!/bin/sh
# uhupgrade as one file: uh.sh in place of the line that reads it. The package carries it so: a camera whose own image has
# no uh.sh (up to 2.1.48) runs it too. Usage: tools/one_file.sh UHUPGRADE UH_SH >FILE
set -eu
[ -s "$2" ]
LINE='. "${UH_LIB:-/usr/share/uhyliant/uh.sh}"' LIB=$2 awk '
	$0 == ENVIRON["LINE"] { found++; while ((getline text < ENVIRON["LIB"]) > 0) print text; next }
	{ print }
	END { if (found != 1) { print "uhupgrade does not read uh.sh with the usual line" >"/dev/stderr"; exit 1 } }' "$1"

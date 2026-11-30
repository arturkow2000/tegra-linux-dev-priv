#!/bin/sh
# Runs a command as USER in a new logind session on seat0, which takes the
# seat, and with it DRM master, from the active session (the compositor).
# The previously active session gets the seat back afterwards, also when the
# command fails. The command starts in USER's home; its output and exit code
# are passed through.
#
# usage, as root on the device: run-in-seat-session.sh USER COMMAND...
set -u

user=$1
shift

prev=$(loginctl show-seat seat0 -p ActiveSession --value)
trap '[ -n "$prev" ] && loginctl activate "$prev"' EXIT

systemd-run --quiet --wait --pipe --collect --unit="seat-session-$$" \
	--uid="$user" -p PAMName=login -p WorkingDirectory=~ \
	-E XDG_SEAT=seat0 -E XDG_SESSION_CLASS=user "$@"

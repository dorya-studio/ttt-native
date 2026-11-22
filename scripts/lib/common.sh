# SPDX-License-Identifier: GPL-3.0-or-later
#
# Shared helpers for the bash scripts under scripts/: logging, errors, retries,
# KEY=VALUE lock files (engines/*.lock) and the module flags (recomp/module_flags.txt). Source it, do not run it:
#
#   . "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/../lib/common.sh"
#
# Works with bash 3.2 (macOS /bin/bash) and Git Bash on Windows, so no bash-4 features.
# Sets REPO_ROOT (the repository root) unless it is already set.

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
	echo "usage: . scripts/lib/common.sh   (a library: provides log, warn, die, need_cmd, retry, load_lock, module_flag_line)"
	[ "${1:-}" = "--help" ] || [ "${1:-}" = "-h" ]
	exit
fi

if [ -n "${COMMON_SH_LOADED:-}" ]; then
	return 0
fi
COMMON_SH_LOADED=1

if [ -z "${REPO_ROOT:-}" ]; then
	REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
fi

# Name used as the log prefix: the script that sourced this file.
COMMON_SCRIPT_NAME=$(basename "${BASH_SOURCE[${#BASH_SOURCE[@]}-1]}")

# log MESSAGE... : progress to stderr (stdout is kept for results).
log() {
	printf '[%s] %s\n' "$COMMON_SCRIPT_NAME" "$*" >&2
}

# warn MESSAGE... : a warning to stderr.
warn() {
	printf '[%s] warning: %s\n' "$COMMON_SCRIPT_NAME" "$*" >&2
}

# die MESSAGE... : an error to stderr, then exit 1.
die() {
	printf '[%s] error: %s\n' "$COMMON_SCRIPT_NAME" "$*" >&2
	exit 1
}

# need_cmd NAME... : die unless every command is on PATH.
need_cmd() {
	local c
	for c in "$@"; do
		command -v "$c" >/dev/null 2>&1 || die "required command not found: $c"
	done
}

# retry ATTEMPTS COMMAND [ARG...] : run COMMAND until it succeeds, at most ATTEMPTS times,
# sleeping 2, 4, 8, ... seconds between attempts. Returns the last exit status.
retry() {
	local attempts=$1 n=1 delay=2 status
	shift
	while :; do
		"$@" && return 0
		status=$?
		if [ "$n" -ge "$attempts" ]; then
			warn "giving up after $n attempts: $*"
			return "$status"
		fi
		warn "attempt $n of $attempts failed (exit $status), retrying in ${delay}s: $*"
		sleep "$delay"
		n=$((n + 1))
		delay=$((delay * 2))
	done
}

# load_lock FILE [KEY...] : read a KEY=VALUE lock file into shell variables.
#
# Format: one KEY=VALUE per line; KEY is [A-Z][A-Z0-9_]*; blank lines and lines starting
# with '#' are ignored; ' #' starts a trailing comment; the value is trimmed. Values are
# never evaluated, so quotes, '$', '`' and '\' are refused rather than interpreted, and a
# list value is space-separated (for x in $VALUE). A key may appear only once.
#
# Every key in FILE is assigned, except that a key named after FILE keeps a non-empty
# value it already has in the environment (repository-variable overrides such as
# MACOS_XCODE). The keys read are listed in LOCK_KEYS.
load_lock() {
	local file=$1 line key value k keep
	shift
	[ -f "$file" ] || die "lock file not found: $file"
	LOCK_KEYS=""
	while IFS= read -r line || [ -n "$line" ]; do
		line=${line%$'\r'}
		line=${line%%[[:space:]]#*}
		line="${line#"${line%%[![:space:]]*}"}"
		line="${line%"${line##*[![:space:]]}"}"
		case "$line" in
		'' | '#'*) continue ;;
		*=*) ;;
		*) die "$file: not KEY=VALUE: $line" ;;
		esac
		key=${line%%=*}
		value=${line#*=}
		value="${value#"${value%%[![:space:]]*}"}"
		case "$key" in
		[A-Z]*) ;;
		*) die "$file: bad key: $key" ;;
		esac
		case "$key" in
		*[!A-Z0-9_]* | PATH | IFS | ENV | HOME | SHELLOPTS | BASHOPTS | BASH_* | PS4 | LOCK_KEYS)
			die "$file: bad key: $key" ;;
		esac
		case "$value" in
		*[\$\`\"\'\\]*) die "$file: $key: quotes, \$, \` and \\ are not allowed in values" ;;
		esac
		case " $LOCK_KEYS " in
		*" $key "*) die "$file: duplicate key: $key" ;;
		esac
		LOCK_KEYS="${LOCK_KEYS:+$LOCK_KEYS }$key"
		keep=""
		for k in "$@"; do
			if [ "$k" = "$key" ] && [ -n "${!key:-}" ]; then
				keep=1
			fi
		done
		[ -n "$keep" ] || printf -v "$key" '%s' "$value"
	done <"$file"
}

# module_flag_line KEY : print the flags of KEY in recomp/module_flags.txt, the only copy of the
# module flags; die when the key is missing or repeated. Call
# it in a plain assignment (x=$(module_flag_line module)), where set -e sees the failure.
module_flag_line() {
	local line
	line=$(sed -n "s/^$1:[[:space:]]*//p" "$REPO_ROOT/recomp/module_flags.txt")
	[ -n "$line" ] || die "recomp/module_flags.txt has no $1 line"
	case "$line" in *$'\n'*) die "recomp/module_flags.txt has more than one $1 line" ;; esac
	printf '%s\n' "$line"
}

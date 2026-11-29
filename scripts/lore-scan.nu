#!/usr/bin/env nu
# Scan a lore.kernel.org mailing list archive for patches touching given paths.
#
# Usage: lore-scan.nu [--list NAME] [--all] [PATH...]
#
# lore's web interface refuses automated clients, but its public-inbox git
# mirrors don't. The list archive is cloned (shallowly, from --since) into
# .cache/lore/ and fetched on every run. Each commit in the archive holds one
# message in the file "m". Messages containing a diff of one of the paths are
# listed, with a link to lore.
#
# By default only messages that arrived since the previous run are shown; the
# position is remembered per list and set of paths. --all shows every match in
# the cached archive.
#
# If external/linux has the ref given by --merged-ref (linux-next by default),
# patches whose subject is found there are marked as merged.

const repo_dir = path self | path dirname | path dirname
const cache_dir = path self | path dirname | path dirname | path join .cache lore

# Escape a string for use in an extended regular expression.
def regex-escape []: string -> string {
    $in | str replace --all --regex '([.^$*+?()\[\]{}|\\])' '\$1'
}

# Strip the "[PATCH v2 3/5]" style prefix from a subject.
def normalize-subject []: string -> string {
    $in | str replace --regex '^(\s*\[[^\]]*\]\s*)+' '' | str trim
}

# Parse the headers of the message on stdin, and the paths it changes.
def parse-message []: binary -> record {
    $in | ^python3 -I -c '
import email, json, re, sys
from email import policy
from email.utils import parsedate_to_datetime
raw = sys.stdin.buffer.read()
m = email.message_from_bytes(raw, policy=policy.default)
def h(name):
    v = m.get(name)
    return " ".join(str(v).split()) if v is not None else ""
try:
    date = parsedate_to_datetime(h("Date")).isoformat()
except Exception:
    date = ""
paths = sorted(set(re.findall(rb"^diff --git a/(\S+) ", raw, re.M)))
print(json.dumps({
    "date": date,
    "from": h("From"),
    "subject": h("Subject"),
    "message_id": h("Message-ID").strip("<>"),
    "paths": [p.decode(errors="replace") for p in paths],
}))
' | from json
}

# List patches on a lore mailing list that touch the given paths.
def main [
    ...paths: string                      # paths to look for (default: drivers/soc/tegra/pmc.c)
    --list (-l): string = "linux-tegra"   # lore list name
    --since: string = "1 year ago"        # history to clone on the first run
    --all (-a)                            # show all matches, not only new ones
    --merged-ref: string = "next/master"  # ref in external/linux to check for merged patches
    --json                                # print JSON, for use from other scripts
] {
    let path = if ($paths | is-empty) { [ "drivers/soc/tegra/pmc.c" ] } else { $paths }
    mkdir $cache_dir
    let archive = $cache_dir | path join $"($list).git"
    let url = $"https://lore.kernel.org/($list)/0"

    if not ($archive | path exists) {
        print -e $"Cloning ($url) since ($since)..."
        ^git clone --quiet --bare $"--shallow-since=($since)" $url $archive
    } else {
        ^git -C $archive fetch --quiet origin "+refs/heads/master:refs/heads/master"
    }

    let head = ^git -C $archive rev-parse master | str trim
    let state_key = $path | sort | str join "\n" | hash md5 | str substring 0..11
    let state_file = $cache_dir | path join $"($list).($state_key).last"
    let last = if ($state_file | path exists) { open --raw $state_file | str trim } else { "" }

    let range = if $all or ($last | is-empty) {
        "master"
    } else if (^git -C $archive merge-base --is-ancestor $last master | complete).exit_code == 0 {
        $"($last)..master"
    } else {
        print -e "Previous position not found in the archive, scanning all of it"
        "master"
    }

    # -G also matches the previous message's lines, which show up as removed,
    # so each candidate is checked again.
    let paths_re = $path | each { regex-escape } | str join "|"
    let regex = $"^diff --git a/\(($paths_re)\) "
    let candidates = ^git -C $archive log $"-G($regex)" --format=%H $range -- m | lines

    let merged_subjects = if (^git -C ($repo_dir | path join external linux) rev-parse --verify --quiet $merged_ref | complete).exit_code == 0 {
        ^git -C ($repo_dir | path join external linux) log --format=%s $"--since=($since)" $merged_ref -- ...$path
        | lines | each { normalize-subject }
    } else {
        []
    }

    let found = $candidates | each {|commit|
        let msg = ^git -C $archive show $"($commit):m" | into binary | parse-message
        let touched = $msg.paths | where {|p| $p in $path }
        if ($touched | is-empty) {
            null
        } else {
            {
                date: ($msg.date | into datetime)
                from: $msg.from
                subject: $msg.subject
                merged: (($msg.subject | normalize-subject) in $merged_subjects)
                link: $"https://lore.kernel.org/($list)/($msg.message_id)/"
            }
        }
    } | compact | sort-by date

    $head | save --force $state_file

    if $json {
        $found | to json
    } else if ($found | is-empty) {
        print -e "No new patches"
    } else {
        $found | update date { format date "%Y-%m-%d" }
    }
}

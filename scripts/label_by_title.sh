#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Dirk Wahrheit
# SPDX-License-Identifier: Apache-2.0
#
# Label pull requests from their Conventional Commit titles, because
# .github/release.yml sorts the release notes by label.
#
#   scripts/label_by_title.sh <number>        # label one pull request
#   scripts/label_by_title.sh --since <ref>   # label the merged pull requests
#                                             # behind <ref>..HEAD that carry
#                                             # none of the labels below
#
# Needs GH_TOKEN with pull-requests: write and GITHUB_REPOSITORY.
#
# The mapping is the one docs/releasing.md describes: feat -> Added, fix and
# revert -> Fixed, perf and refactor -> Changed, while docs, build, ci, test
# and chore stay out of the notes. A breaking change -- `!` after the type, or
# a `BREAKING CHANGE:` line in the description, which becomes the squash
# commit's body -- goes under Breaking whatever its type.
#
# One pull request is what label-by-title.yml runs on each edit. --since is
# what release-please.yml runs before it writes the notes: a pull request from
# a fork gets a read-only token there, so that workflow cannot label it, and
# it would land under Other. --since leaves a pull request alone once it
# carries any of the labels, so a label set by hand stays.
set -euo pipefail

: "${GITHUB_REPOSITORY:?}"

# The labels this script owns, one of them at a time, so a title edited from
# feat to fix swaps the label rather than adding one. A type not listed gets
# none of them and lands under Other.
managed="breaking-change enhancement bug changed skip-changelog"

wanted_label() {
  local title="$1" body="$2" type="" bang="" wanted
  local conventional='^([a-z]+)(\([^)]*\))?(!?): '
  if [[ "$title" =~ $conventional ]]; then
    type="${BASH_REMATCH[1]}"; bang="${BASH_REMATCH[3]}"
  fi
  case "$type" in
    feat) wanted=enhancement ;;
    fix|revert) wanted=bug ;;
    perf|refactor) wanted=changed ;;
    docs|build|ci|test|chore) wanted=skip-changelog ;;
    *) wanted="" ;;
  esac
  if [ -n "$bang" ] || grep -qE '^BREAKING[ -]CHANGE: ' <<< "$body"; then
    wanted=breaking-change
  fi
  printf '%s' "$wanted"
}

# label <number> <only-if-unlabelled>
label() {
  local number="$1" only_unlabelled="$2" pr title body current wanted has l
  # Checked here: set -e is off in a function called with ||.
  pr=$(gh api "repos/$GITHUB_REPOSITORY/pulls/$number") || return 1
  title=$(jq -r '.title' <<< "$pr")
  body=$(jq -r '.body // ""' <<< "$pr")
  current=$(jq -r '[.labels[].name] | join(" ")' <<< "$pr")
  if [ "$only_unlabelled" = 1 ]; then
    for l in $managed; do
      case " $current " in *" $l "*)
        echo "#$number '$title': already labelled $l"
        return 0 ;;
      esac
    done
  fi
  wanted=$(wanted_label "$title" "$body")
  local args=()
  for l in $managed; do
    case " $current " in *" $l "*) has=1 ;; *) has=0 ;; esac
    if [ "$l" = "$wanted" ] && [ "$has" = 0 ]; then args+=(--add-label "$l"); fi
    if [ "$l" != "$wanted" ] && [ "$has" = 1 ]; then args+=(--remove-label "$l"); fi
  done
  if [ "${#args[@]}" = 0 ]; then
    echo "#$number '$title': nothing to change (${wanted:-no managed label})"
  else
    gh pr edit "$number" --repo "$GITHUB_REPOSITORY" "${args[@]}" || return 1
    echo "#$number '$title': ${args[*]}"
  fi
}

case "${1:-}" in
  --since)
    since="${2:?--since needs a ref}"
    # The pull requests come from GitHub's commit-to-PR link rather than the
    # "(#N)" in a squash subject, which a contributor's title could fake or
    # leave out. A commit pushed straight to main has none.
    # One failed call skips that commit or pull request, not the rest.
    commits=$(git rev-list "$since..HEAD")
    # gh prints an error's body on stdout, so only a successful call's output
    # is kept.
    numbers=$(for sha in $commits; do
      if out=$(gh api "repos/$GITHUB_REPOSITORY/commits/$sha/pulls" \
        --jq '.[] | select(.merged_at != null and .base.ref == "main") | .number'); then
        printf '%s\n' "$out"
      else
        echo "::warning::no pull request lookup for $sha" >&2
      fi
    done | sort -un)
    failed=0
    for n in $numbers; do
      label "$n" 1 || { echo "::warning::#$n not labelled"; failed=1; }
    done
    exit "$failed"
    ;;
  ''|-*)
    echo "usage: $0 <number> | --since <ref>" >&2
    exit 2
    ;;
  *)
    label "$1" 0
    ;;
esac

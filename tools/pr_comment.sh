#!/usr/bin/env bash
# Posts FILE on pull request $PR, replacing the earlier comment that starts with MARKER.
# usage: pr_comment.sh MARKER FILE    (needs GH_TOKEN, GITHUB_REPOSITORY and PR)
set -euo pipefail
marker=$1 file=$2
id=$(gh api "repos/$GITHUB_REPOSITORY/issues/$PR/comments" --paginate \
  -q ".[] | select(.body | startswith(\"$marker\")) | .id" | head -1)
if [ -n "$id" ]; then
  gh api -X PATCH "repos/$GITHUB_REPOSITORY/issues/comments/$id" -F body=@"$file" >/dev/null
else
  gh api "repos/$GITHUB_REPOSITORY/issues/$PR/comments" -F body=@"$file" >/dev/null
fi

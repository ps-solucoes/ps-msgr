#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Succeeds only if ci.yml passed on the commit of REF (a tag, or a commit),
# waiting for its run to appear and to end. release.yml runs it before it
# publishes; it only reads, so it runs anywhere gh is logged in:
#
#   .github/ci-passed.sh v1.2.0
#
# Only the run of a push counts: a pull request's run tests a merge commit.
set -eu

ref=$1
sha=$(gh api "repos/{owner}/{repo}/commits/$ref" --jq .sha) || {
    echo "ci-passed.sh: no commit for $ref" >&2
    exit 1
}
runs="repos/{owner}/{repo}/actions/workflows/ci.yml/runs?event=push&head_sha=$sha"

# main and the tag are pushed together: the run may not exist yet.
tries=10
while :; do
    # The newest run; rerunning a run keeps its id and replaces its result.
    run=$(gh api "$runs" --jq '.workflow_runs[0] // empty
        | "\(.id) \(.status) \(.conclusion) \(.html_url)"')
    # shellcheck disable=SC2086  # split into its four fields
    set -- $run
    if [ $# = 0 ]; then
        tries=$((tries - 1))
        if [ $tries = 0 ]; then
            echo "ci-passed.sh: ci never ran on $sha ($ref)." \
                "It runs on the last commit of each push to main:" \
                "tag one of those." >&2
            exit 1
        fi
        echo "no ci run on $sha yet"
    elif [ "$2" = completed ]; then
        break
    else
        echo "ci is $2: $4"
    fi
    sleep 30
done

case $3 in
    success)
        echo "ci passed on $sha ($ref): $4"
        ;;
    cancelled)
        echo "ci-passed.sh: ci was cancelled on $sha ($ref): $4" >&2
        echo "The next push to main does that. Once no ci run is going on" \
            "main (they cancel each other), run 'gh run rerun $1', then" \
            "rerun the failed jobs of this release." >&2
        exit 1
        ;;
    *)
        echo "ci-passed.sh: ci did not pass on $sha ($ref), $3: $4" >&2
        echo "If the commit is at fault, fix it on main and release that as" \
            "a new version. If not, run 'gh run rerun $1 --failed', then" \
            "rerun the failed jobs of this release." >&2
        exit 1
        ;;
esac

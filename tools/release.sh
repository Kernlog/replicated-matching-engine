#!/usr/bin/env bash
# Builds HEAD from scratch into OUT: the stripped node, its symbols, its SBOM, its image, the
# licenses of what it contains, and the tools that test them. Two runs on any two machines give the
# same bytes.
# usage: tools/release.sh OUT TAG|dev [option for docker buildx create]...
set -euo pipefail
[ $# -ge 2 ] || { sed -n 's/^# usage: /usage: /p' "$0" >&2; exit 2; }
version=$2
mkdir -p "$1"
out=$(cd "$1" && pwd)
shift 2
cd "$(dirname "$0")/.."
refuse() { echo "tools/release.sh: $1" >&2; exit 1; }

[ -z "$(ls -A "$out")" ] || refuse "$out is not empty"
# The build sees only the commit, never the tree; a dirty one would still mean an edited script.
[ -z "$(git status --porcelain)" ] || refuse "the tree has changes that no commit records"
commit=$(git rev-parse HEAD)
if [ "$version" != dev ]; then
  [[ "$version" =~ ^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9a-z.]+)?$ ]] ||
    refuse "a release is tagged like v1.2.3 or v1.2.3-rc.1, not $version"
  [ "$(sed -n 's/^project(.* VERSION \([0-9.]*\) .*/\1/p' CMakeLists.txt)" = "$(sed 's/^v//; s/-.*//' <<< "$version")" ] ||
    refuse "CMakeLists.txt names another version than $version"
  [ "$(git rev-parse -q --verify "refs/tags/$version^{commit}")" = "$commit" ] ||
    refuse "$version is not a tag of HEAD"
fi

# A new builder has nothing to reuse, and its version decides how layers are packed.
builder=rme-release-$$
trap 'docker buildx rm "$builder" >/dev/null 2>&1' EXIT
docker buildx create --name "$builder" --driver docker-container \
  --driver-opt image=moby/buildkit:v0.35.2@sha256:806a47f64ca083ba5729962932a9a5221cce2caf09948e20e671161835091f0c \
  "$@" >/dev/null
build() {
  git archive "$commit" | docker buildx build --builder "$builder" --platform linux/amd64 --provenance=false \
    --build-arg "RME_VERSION=$version" --build-arg "RME_COMMIT=$commit" \
    --build-arg "SOURCE_DATE_EPOCH=$(git log -1 --format=%ct "$commit")" "$@" -
}
build --target release --output "type=local,dest=$out"
build --target node --output "type=docker,name=rme-node:$version,rewrite-timestamp=true,dest=$out/rme_node.image.tar"
cd "$out"
sha256sum rme_node rme_node.debug rme_node.cdx.json rme_node.image.tar LICENSES.txt | tee SHA256SUMS

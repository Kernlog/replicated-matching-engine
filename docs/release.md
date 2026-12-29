# Releasing

A release is one commit on `main`, built by Buck2 from nothing, tested as the exact bytes that ship,
and signed. `.github/workflows/release.yml` does all of it except publishing.

| File | What it is |
|---|---|
| `rme_node` | the node, link-time optimized and stripped; needs an x86-64-v3 CPU, glibc 2.38 and GCC 13's libstdc++, or newer |
| `rme_node.debug` | its symbols, for debuggers and crash dumps |
| `rme_node.image.tar` | the image: that same binary on a base with no shell and no package manager |
| `rme_node.cdx.json` | the SBOM (CycloneDX): every library linked in, every package in the image |
| `SHA256SUMS` | hashes of the four above |
| `provenance.sigstore.json` | signed statement of the workflow, commit and tag that made them |
| `sbom.sigstore.json` | the SBOM, signed for the same files |

## Making one

1. Rehearse it: `gh workflow run release.yml --ref main`. A run started by hand does everything but
   sign, and stamps the binary `dev`, whatever it runs on. Signing is rehearsed only by an `-rc` tag,
   since every signature stays in Sigstore's public log for good.
2. Tag a commit that is on `main`, as `v1.2.3` or `v1.2.3-rc.1`, and push the tag. A candidate that
   passed is promoted by tagging the same commit again as `v1.2.3`; that builds and tests it again,
   since the version is part of the binary.
3. The workflow builds on two machines and stops unless every byte matches. It then runs all tests in
   `lto`, replays 10M commands against a gcc build of the same commit, and kills, partitions and wipes
   a cluster of the image, with log compaction and without. Only then does it sign.
4. Verify the `release` artifact as below. Workflow artifacts expire, so publish it soon.

**Publishing is a manual step for the owner**, and nothing in the repository does it:

```sh
gh run download RUN_ID --name release --dir release && cd release && chmod +x rme_node
gh release create v1.2.3 --verify-tag --notes "..." -- *   # add --prerelease for an -rc tag
skopeo copy --preserve-digests "oci-archive:rme_node.image.tar" docker://REGISTRY/rme-node:v1.2.3
```

`skopeo` keeps the digest that was signed. `docker push` may pack the layers again and change it.

## Verifying one

Who made it, from what:

```sh
sha256sum -c SHA256SUMS
gh attestation verify rme_node --repo Kernlog/replicated-matching-engine \
  --signer-workflow Kernlog/replicated-matching-engine/.github/workflows/release.yml \
  --source-ref refs/tags/v1.2.3 --deny-self-hosted-runners
```

The checksums only catch accidents, since whoever replaces a file can replace them too. The
attestation is the real check. **Always pass `--source-ref` with the tag**: without it, a file signed for
another tag, or by a branch whose copy of the workflow signs, passes too. The same command takes
`rme_node.image.tar` or `oci://REGISTRY/rme-node:v1.2.3`,
and `--bundle provenance.sigstore.json` reads the signature from the file instead of from GitHub.

Without trusting GitHub's machines, on any x86-64 Linux with docker:

```sh
git checkout v1.2.3 && tools/release.sh /tmp/rebuilt v1.2.3 && diff /tmp/rebuilt/SHA256SUMS SHA256SUMS
```

## From a running node back to its source

`rme_node --version` prints the version, commit, build mode, toolchain hash and compiler, and the node
logs the same line when it starts. The image carries the version and commit as labels.

```sh
docker exec CONTAINER /usr/local/bin/rme_node --version
gh attestation verify rme_node --repo Kernlog/replicated-matching-engine \
  --source-ref refs/tags/v1.2.3 --format json   # names the run that built it
```

The version reaches the compiler as Buck2 configuration that one small file reads, so a stamped build
recompiles that file and links again, and every other object is what an unstamped build makes. Builds
outside `tools/release.sh` say `dev` and `unknown`. The script takes the commit from git, refuses a
tree with changes or a tag that is not on that commit, and the build sees only what `git archive`
gives it.

For a crash, put `rme_node.debug` next to the binary. `readelf -n` shows the same build ID in both.

A healthy container has loaded its data and accepts clients on its port. It may still be catching up,
or have no leader: watch the log for `leader`.

## Rolling back

Published versions are never replaced: a bad one is followed by a new one. Whether the previous image
can take over depends on what changed since, so look before deploying, not after. Nothing tests this.

| Changed since the previous version | Rolling back |
|---|---|
| neither format | one node at a time by image digest, waiting for each to log a leader |
| what nodes send each other | **not node by node**: the versions refuse each other. Stop every node, then start all of them on the old image |
| the WAL, snapshot or hard state | **not possible**: the old version cannot read the data, nor a snapshot a newer leader sends it. Fix forward |

[#135](https://github.com/Kernlog/replicated-matching-engine/pull/135) is in the second row, for the
upgrade as well as the rollback: it changed the peer frame type, so all nodes have to move across it
together. The limits on sessions and results changed it again, and need more than that.

### Upgrading to the limits on sessions and results

Peer frame type 3 stands for a new rule: a replica forgets sessions past 524,288 and drops results past
524,288 events. A node replays its log from its last snapshot, by the rules of the version it runs. If
the state was ever past a limit, the old version applied commands that the new one refuses, and nodes
that replay from different snapshots end up with different order books. An order that was acked can be
missing on some of them. **Nothing detects this**: a node only refuses to start if the snapshot itself is
past a limit.

If the state cannot have been past a limit, stop every node, then start all of them on the new version.
A `snapshot` file has 32 bytes for each session and 40 for each event of a result, so it stays below
16 MB until the state is near one. If it may have been, first on the old version:

1. Stop new registrations, and keep commands flowing until 2^20 more entries are committed. Sessions that
   sent nothing meanwhile have then expired. An idle cluster writes no entries, so waiting is not enough.
2. Check that the snapshots are below 16 MB again.
3. Wait until every node has written a snapshot after that point, so that no node replays an older entry.
4. Stop every node, then start all of them on the new version.

Readers of the market data feed run the same rules on the same entries, and the feed does not say which
version it comes from. Upgrade them together with the nodes.

Going back has the same danger: once the new version has forgotten a session or dropped a result, the old
one would replay those entries by its own rules. Stopping all nodes and starting them on the old image is
safe only if that has not happened since the oldest of their snapshots, and nothing logs it. If the state
may have reached a limit, treat this change as one of the third row, and fix forward.

## What is guaranteed

- **The bytes tested are the bytes signed.** The binary in the image, the binary the chaos nodes ran
  and the released file are compared, and nothing is rebuilt in between. Unit tests are separate
  binaries, compiled from the same commit with the same toolchain and flags.
- **No cached object can get in.** The build runs in a new builder with the cache off. Downloads (the
  base images, Ubuntu's packages, Buck2, the libraries) are pinned by hash or by a dated snapshot of
  Ubuntu's signed archive.
- **It can be rebuilt bit for bit** from the commit alone, on another machine, while the snapshot and
  the base images are still served.
- **SLSA Build Level 2.** The provenance is made and signed by GitHub, not by our build steps.

## What is not

- **Level 3** would need the build in a separate reusable workflow, so that a change to this one could
  not affect what the signature says.
- **A signature says where a file came from, not that it is good.** A tag runs the workflow found in
  the tagged commit, so whoever can push a `v*` tag can also change these rules. Restrict who can
  create them with a repository ruleset, and check that the signed commit is on `main`.
- **Reproducible does not mean trustworthy.** Two builds agree even if the pinned compiler is
  malicious.
- **Build actions can reach the network** inside the container, which has no user namespaces to take it
  away. Two builds that fetched something different would not match; two that fetched the same would.
- **The chaos runs are short** and use random timing. They catch a broken build, not a rare race; the
  nightly runs and the simulator look for those.
- **Performance is not checked** by the release.

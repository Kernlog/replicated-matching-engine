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

Only for a cluster that ran a commit from before v0.1.0. Every release has the limits.

Peer frame type 3 stands for a new rule: a replica forgets sessions past 524,288 and drops results past
524,288 events. A node replays its log from its last snapshot, by the rules of the version it runs. If
the state went past a limit after that snapshot, the old version applied commands that the new one
refuses, and orders that were acked are gone: on every node, or only on those with an older snapshot,
which then hold different order books. **Nothing shows this.** The nodes start, are healthy and log no
warning. A node refuses to start only if the snapshot itself is past a limit.

If the state cannot have been past a limit, stop every node, then start all of them on the new version.
Judge that by how many sessions clients open, not by the size of the `snapshot` files. Those show the
state as it was up to 200,000 entries ago, and one entry can open over a thousand sessions: a cluster
with 600,000 of them had snapshots of 1 kB. If in doubt, do this first, on the old version:

1. Start any node that runs with `--snapshot-every=0` again without it, since it writes no snapshots.
2. Stop every program that opens sessions. The nodes have no switch for it, and most clients open one
   when they start, so it is simplest to stop them all. Step 4 then ends their sessions, so a client
   that does not know whether its last command was applied has to find out first.
3. Keep commands flowing until every node has replaced its `snapshot`, which takes 100,000 to 200,000
   entries. Note the highest index any of them ends at. It is the first number in the file, and in no
   log:

   ```sh
   docker cp NODE:/data/snapshot . && od -An -tu8 -N8 snapshot && ls -l snapshot
   ```

4. Go on until the snapshot of **every** node ends at that index plus 1,048,576, or later. Sessions
   that sent nothing meanwhile have expired by then, and no node replays an entry from before. An idle
   cluster writes no entries, so waiting is not enough. Entries are not commands either: one client
   that waits for each answer adds one per command, so this takes about half an hour at 600 a second,
   but commands sent without waiting share entries, up to a hundred in each. A cancel for an order that
   never existed is enough, and leaves the book as it is. `loadgen` places real orders, so keep it away.
5. Check that every one of these snapshots is below 16 MB: 32 bytes for each session and 40 for each
   event of a result.
6. Stop every node, then start all of them on the new version.

Readers of the market data feed run the same rules on the same entries, and the feed does not say which
version it comes from. Upgrade them together with the nodes.

If a node exits with `snapshot does not decode, or is past the limits of this version`, or acked orders
are missing, stop every node at once and start all of them on the old version. Until the new one has
written a snapshot, the old one replays the same log by its own rules and has every acked order again.
Commands that the new version refused in between then count as applied. After that, follow the steps.

Nodes on different versions log that they refuse each other, every 5 s, as in
`node 1 refuses node 3: it sent Raft frame type 3, not 2; all nodes must run the same version`. A cluster
upgraded node by node looks like that and has no node to spare until the last one is done.

Going back later has the same danger: once the new version has forgotten a session or dropped a result,
the old one would replay those entries by its own rules, and orders that clients were told were refused
appear on some nodes. Stopping all nodes and starting them on the old image is safe only if that has
not happened since the oldest of their snapshots, and nothing logs it. If the state may have reached a
limit, treat this change as one of the third row, and fix forward.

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

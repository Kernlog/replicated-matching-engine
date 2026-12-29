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

1. Try it first: `gh workflow run release.yml --ref main`. A run without a tag does everything,
   but stamps the binary `dev`. It signs too, and each signature stays in Sigstore's public log for
   good, so dry runs are for changes to the release itself.
2. Tag a commit that is on `main`, as `v1.2.3` or `v1.2.3-rc.1`, and push the tag.
3. The workflow builds on two machines and stops unless every byte matches. It then runs all tests in
   `lto`, replays 10M commands against a gcc build of the same commit, and kills, partitions and wipes
   a cluster of the image, with log compaction and without. Only then does it sign.
4. Verify the `release` artifact as below. Workflow artifacts expire, so publish it soon.

**Publishing is a manual step for the owner**, and nothing in the repository does it:

```sh
gh run download RUN_ID --name release --dir release && cd release && chmod +x rme_node
gh release create v1.2.3 --verify-tag --notes "..." -- *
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
attestation is the real check. **Always pass `--source-ref` with the tag**: dry runs are signed too, and
without it one would pass. The same command takes `rme_node.image.tar` or `oci://REGISTRY/rme-node:v1.2.3`,
and `--bundle provenance.sigstore.json` reads the signature from the file instead of from GitHub.

Without trusting GitHub's machines, on any x86-64 Linux with docker:

```sh
git checkout v1.2.3 && tools/release.sh /tmp/rebuilt && diff /tmp/rebuilt/SHA256SUMS SHA256SUMS
```

## From a running node back to its source

`rme_node --version` prints the version, commit, build mode, toolchain hash and compiler, and the node
logs the same line when it starts. The image carries the version and commit as labels.

```sh
docker exec CONTAINER /usr/local/bin/rme_node --version
gh attestation verify rme_node --repo Kernlog/replicated-matching-engine --format json   # the build's run
```

The version reaches the compiler as Buck2 configuration that one small file reads, so a stamped build
recompiles that file and links again, and every other object is what an unstamped build makes. Builds
outside `tools/release.sh` say `dev` and `unknown`. The script takes the commit from git and refuses a
tree with changes, and the build sees only what `git archive` gives it.

For a crash, put `rme_node.debug` next to the binary. `readelf -n` shows the same build ID in both.

## Rolling back

Deploy the previous version's image by digest, one node at a time, and wait for each to log that it has
a leader before the next. Published versions are never replaced: a bad one is followed by a new one.

A rollback changes the binary, not the data. Nothing tests that an older node reads a newer one's data
directory, so check that no release in between changed the WAL, snapshot or hard state format. If one
did, clear the directory and rejoin with `--lost-state`, one node at a time ([losing a disk](architecture.md#losing-a-disk)).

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

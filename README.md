# replicated-matching-engine

[![ci](https://github.com/Kernlog/replicated-matching-engine/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Kernlog/replicated-matching-engine/actions/workflows/ci.yml)
[![chaos](https://github.com/Kernlog/replicated-matching-engine/actions/workflows/chaos.yml/badge.svg?branch=main)](https://github.com/Kernlog/replicated-matching-engine/actions/workflows/chaos.yml)
[![release](https://github.com/Kernlog/replicated-matching-engine/actions/workflows/release.yml/badge.svg?event=push)](https://github.com/Kernlog/replicated-matching-engine/releases)

A limit order book replicated across three nodes with Raft, written in C++20.

Clients send orders to the leader. An order is acknowledged once a majority of nodes has it on disk and
the leader has matched it, so losing any one node loses nothing. Every node runs the same deterministic
engine on the same log and publishes the result as a UDP market data feed.

## Run it

```sh
docker compose up -d --wait
tools/buck2 run //tools:loadgen -- --rate 20000 --seconds 10 \
  --member 127.0.0.1:7001 --member 127.0.0.1:7002 --member 127.0.0.1:7003
```

This builds the image and starts three nodes, then sends 20,000 orders a second and prints the latency.
Nothing is authenticated or encrypted, so keep the ports on a private network.

## Build and test

Linux x86-64. [Buck2](https://buck2.build) and the compiler are fetched on first use.

```sh
tools/buck2 build //...
tools/buck2 test //tests/...
tools/buck2 run //tools:sim -- --seeds 1..100   # crashes, partitions and lost disks, from a seed
```

## Docs

- [Architecture](docs/architecture.md)
- [Building](docs/build.md)
- [Benchmarks](docs/benchmarks.md)
- [Releasing](docs/release.md)
- [Bug log](docs/bug-log.md)

## License

[Apache 2.0](LICENSE)

# replicated-matching-engine

A limit order book replicated over three nodes with Raft, in C++20. An order is acknowledged once a
majority of the nodes has it on disk and the leader has matched it, so it survives the loss of any one
machine. A new leader takes over by itself.

- **Deterministic:** every node applies the same log and ends up with the same book, byte for byte.
- **Exactly once:** a client can resend a command after a lost connection, and it is applied once.
- **Bounded:** no client, and no node that is away, can use up a node's memory.
- **Tested against failure:** a simulator replays thousands of crash, partition and disk-loss schedules
  from a seed, and chaos runs do the same to real nodes.

## Run it

Three nodes from the released image, for x86-64 with AVX2:

```sh
RME_IMAGE=ghcr.io/kernlog/rme-node:v0.1.0 docker compose up -d --wait --no-build
docker compose logs | grep "role 3"      # the leader
```

Then send it 20,000 orders a second for ten seconds:

```sh
tools/buck2 run //tools:loadgen -- --rate 20000 --seconds 10 \
  --member 127.0.0.1:7001 --member 127.0.0.1:7002 --member 127.0.0.1:7003
```

`gateway/client.hpp` is the C++ client: it finds the leader, resends what was lost, and gives back each
command's fills. `md/subscriber.hpp` follows the market data feed.

For real use:

- **Keep the ports on a private network.** Neither clients nor nodes are authenticated, and nothing is
  encrypted.
- **Give every node a machine and a disk of its own.** On one shared disk, a stall stops all three.

## Build and test it

```sh
tools/buck2 build //...            # fetches its own compiler
tools/buck2 test //tests/...
tools/buck2 run //tools:sim -- --seeds 1..1000
```

Buck2 makes the binaries that ship. CMake works too, as a second, independent build:
`cmake --preset release && cmake --build --preset release && ctest --preset release`.

## Read on

| | |
|---|---|
| [Architecture](docs/architecture.md) | threads, ordering rules, storage, recovery, and how each layer is tested |
| [Building](docs/build.md) | Buck2, the cache, and what makes a build reproducible |
| [Releasing](docs/release.md) | versions, branches, verifying a release, upgrading and rolling back |
| [Benchmarks](docs/benchmarks.md) | latency, throughput and failover, and how they were measured |
| [Bug log](docs/bug-log.md) | every bug that fuzzing, simulation, chaos or review found, with its cause and test |
| [Changelog](CHANGELOG.md) | what each version changed |

## License

[Apache 2.0](LICENSE)

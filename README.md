# calcite-section-store

Standalone `calcite_v1` native plugin implementing the `chunk_storage` provider (`PROVIDER_CHUNK_STORAGE = 1`) with section-level delta saves, single-file power-cut-atomic `.cnr` regions, and Zstd compression.

Built in pure safe Calx (`calx build --plugin --release`, `--safe-only` + `--fuel`), blessing only `calcite.abi`.

## Format Overview (`.cnr` + CNB3)

- **Single-file region (`r.X.Z.cnr`):** Two alternating 37,120-byte root slots (`HEADER_SIZE = 74,240`), each protected by a 64-bit `XXH64` checksum and monotonic generation counter. New regions are written to `r.X.Z.cnr.pending-*.tmp`, synced, and published with `rename_synced`.
- **Copy-on-write 256-byte extents:** Every extent referenced by the active root slot stays reserved until the inactive root slot is written and synced. Contiguous allocations are coalesced into 1–3 write syscalls per batch.
- **Section deltas (CSDL v2 / CNB3):** Each chunk stores an immutable Zstd level 1 base plus at most one cumulative Zstd level `-1` (or uncompressed raw when `<= 243 B`, fitting in one 256-byte sector) patch containing only modified sections and changed root fields. Unchanged sections emit a 1-byte `OP_SAME`. Base cache hits skip all disk reads on save; warm reads stream directly into one pre-reserved output buffer with zero intermediate section copies.
- **Lossless NBT:** Preserves unknown tags, key ordering, and custom data verbatim. Supports raw-NBT section mode (`mode = "nbt"`, default and fastest across the NBT plugin ABI) and binary-palette mode (`mode = "binary"`).

## The plugin's store (`store.cnr`)

The plugin keeps one append-only log per dimension, `store.cnr`, with an index file per region (the regions above belong to the offline library and CLI).

- **Patches:** a changed chunk is appended as its newest snapshot, compressed with its base snapshot as the dictionary. Past half the base's size, the chunk gets a new base.
- **Compaction:** once at least 16 MB and a third of the log is no longer used, what still is gets copied to a new log. Every 128 KB of saves copy about 4 MB, before a save and never inside a flush, and a rename puts the new log in place. While it runs, the disk holds both. An unfinished compaction starts over at the next start. If one fails, the store goes on without it until the next start, and `compact.failed` in the store's folder says why.
- **After a crash:** a start that doesn't follow a clean stop makes the index anew from the log, up to the last finished flush, and clears what is behind it.
- **Versions:** 0.2.5 and 0.2.4 read each other's stores. The first start of 0.2.5 after 0.2.4 reads the whole log once, as 0.2.4 could leave its index behind the log. 0.2.4 reads what 0.2.3 wrote. 0.2.3 reports chunks that 0.2.4 patched as corrupt, so keep a backup to go back.

## Benchmarks

### On a Calcite server

Version 0.2.4 in a world of 9,216 generated chunks. Each round of edits changed one block in each of 1,024 chunks, followed by `save-all flush`.

| | Anvil | Section Store |
| --- | ---: | ---: |
| World size, freshly generated | 135 MB | **110 MB** |
| World size, after three rounds of edits | 149 MB | **120 MB** |
| Saving 1,024 edited chunks, world in memory | **0.2–0.3 s** | 0.5–0.7 s |
| Saving 1,024 edited chunks, world on disk | **0.7–0.8 s** | 1.7–1.9 s |

Saves are about 2.5x slower than Anvil's here, unlike in the library benchmarks below.

### The library on its own

These ran an earlier version outside a server, on `.cnr` regions rather than the plugin's `store.cnr`. They don't predict how fast a server saves.

6 rotating rounds (+ discarded warmup), 1,024 chunks, 4 workers, 5 edit cycles, `fsync` enabled on disk-backed ext4 (Linux x86_64, Calx `0.1.0-nightly.202612121502`). Median `[min, max]`:

#### Fresh Overworld (`r.0.0.mca`, 1,024 chunks)

| Writer | Initial save (ms) | Repeated save (ms) | Warm read (ms) | Final size |
| --- | ---: | ---: | ---: | ---: |
| Anvil Deflate (8×128) | 326.7 `[276.7, 347.2]` | 326.9 `[286.7, 367.4]` | 26.4 `[16.8, 31.7]` | 9.00 MB |
| Anvil LZ4 (8×128) | 266.9 `[262.2, 281.2]` | 270.3 `[251.1, 282.2]` | 19.9 `[11.5, 21.0]` | 11.65 MB |
| CNB3 + `.cnr` binary (8×128) | 276.3 `[258.6, 308.2]` | 234.9 `[219.3, 257.9]` | 26.5 `[16.4, 26.8]` | 7.43 MB |
| Plugin batched `save`+`flush` (`nbt`, 1×1024) | 85.9 `[69.1, 88.6]` | 52.5 `[48.1, 57.1]` | 18.3 `[16.8, 36.0]` | 8.42 MB |
| Plugin batched `save`+`flush` (`binary`, 1×1024) | 80.9 `[74.1, 87.1]` | 53.2 `[50.4, 56.7]` | 17.6 `[16.0, 36.9]` | 8.21 MB |

#### Hermitcraft Season 10 Overworld (`r.0.0.mca`, 1,024 chunks)

| Writer | Initial save (ms) | Repeated save (ms) | Warm read (ms) | Final size |
| --- | ---: | ---: | ---: | ---: |
| Anvil Deflate (8×128) | 382.1 `[346.2, 517.6]` | 490.5 `[406.9, 556.8]` | 49.6 `[28.0, 179.5]` | 13.83 MB |
| Anvil LZ4 (8×128) | 357.4 `[309.1, 452.3]` | 336.7 `[316.8, 367.2]` | 27.7 `[26.1, 28.4]` | 20.84 MB |
| CNB3 + `.cnr` binary (8×128) | 310.7 `[283.5, 333.8]` | 287.5 `[243.3, 317.6]` | 34.2 `[24.5, 42.6]` | 13.55 MB |
| Plugin batched `save`+`flush` (`nbt`, 1×1024) | 145.2 `[129.1, 238.8]` | 67.0 `[62.4, 80.9]` | 23.3 `[22.9, 42.7]` | 15.50 MB |
| Plugin batched `save`+`flush` (`binary`, 1×1024) | 145.2 `[137.6, 147.4]` | 72.1 `[67.2, 74.3]` | 29.7 `[28.7, 31.0]` | 15.10 MB |

*Note on batched size:* flushing all 1,024 chunks in one root flip keeps all 1,024 previous patches reserved until the flip completes, adding ~0.8–1.5 MB steady-state space compared to 128-chunk batches while cutting repeated save latency to 52–67 ms.

#### Calcite Server Worker Rig (256 synthetic chunks, 4 workers, 6 rounds)

| Writer | Repeated save (ms) | Final size |
| --- | ---: | ---: |
| Anvil Deflate | 91.2 `[66.0, 109.8]` | 3.68 MB |
| Anvil LZ4 | 67.4 `[62.6, 71.1]` | 6.08 MB |
| CNB3 + `.cnr` | 55.6 `[53.5, 68.2]` | 1.75 MB |

## Prerequisites

Clone beside a checkout of [Calcite](https://github.com/ellipog/calcite) (or adjust the `calcite` SDK path in `calx.toml`) with a Calx nightly supporting `--plugin` on `PATH`:

```text
parent/
  calcite/
    plugins/sdk/
  calcite-section-store/
```

## Build, Test, and Package

```bash
# 1. Run unit, sector-reuse, single-slot fallback, dual-slot corruption, and staged-flush tests
CALX_LEAKS=1 calx tests/store_test.calx

# Failing files and power cuts, also in turns with 0.2.4 (its sources are in tests/v024), then about a minute of random ones
CALX_LEAKS=1 calx tests/recovery_test.calx
calx --release tests/recovery_soak.calx

# 2. Build the --safe-only native plugin and package dist/section_store.calcite
./tools/package.sh

# 3. Exercise the compiled libsection_store.so through a C calcite_v1 mock host
cc -O2 -Wall -Wextra -I ../calcite/plugins/sdk/include tests/abi_host_test.c -ldl -o abi_host_test
./abi_host_test dist/libsection_store.so

# 4. Run offline CLI (import, export, check, or batched benchmark)
calx build --release tools/cli.calx -o section_store_cli
./section_store_cli bench /path/to/r.0.0.mca 6 4 5
```

## Notes for Calcite's `chunk_storage` Provider API

Building this plugin directly against `calcite_v1` surfaced four concrete gaps worth considering when wiring `chunk_storage` in Calcite:

1. **Persistent instance / state across calls:** `std.plugin.Heap.run` resets plugin memory after every `on_call`. Because `--safe-only` forbids mutable globals, a safe storage plugin cannot retain open `std.fs.File` handles, an in-memory `BaseCache`, or an in-memory staging queue across `save`/`load`/`flush` calls (the ABI wrapper here falls back to a `.stage.bin` append log). Running `chunk_storage` in a persistent `std.plugin.Instance` eliminates reopen overhead and unlocks the full 52–67 ms batched path.
2. **Dimension / world directory identity:** When claiming target `""` (all worlds), `load`/`save`/`flush` payloads do not carry a world handle or world storage path. Passing either a world handle or per-world claim handle + storage directory avoids requiring plugins to hardcode `dimensions = [...]` and a separate `data_dir` in config.
3. **Chunk deletion op:** `chunk_storage` currently defines `load (0)`, `save (1)`, and `flush (2)`. Adding a `delete (3)` op (or defining empty NBT on `save` as delete) lets worlds trim or regenerate chunks cleanly.
4. **Optional batch / pre-indexed fast path:** A `save_batch` op (or optional section offsets on `save`) avoids re-scanning NBT on save when Calcite's chunk serializer already knows each section's byte boundary.

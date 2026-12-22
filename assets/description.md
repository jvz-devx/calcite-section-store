**Section Store** is a drop-in chunk storage backend for Calcite that replaces vanilla Anvil region files (`.mca`) with a faster, smaller, crash-safe format (`.cnr`).

### At a glance

- **Up to 6-7x faster saves** than Anvil Deflate (**~5x faster** than Anvil LZ4) when saving modified chunks
- **Up to 2x faster chunk reads** on dense survival worlds
- **Up to 2x smaller on disk** than Anvil Deflate (**up to 3.5x smaller** than Anvil LZ4) on Calcite server worlds
- **Crash & power-cut safe** — atomic region commits with checksums keep your world intact if the server crashes or loses power mid-save
- **100% lossless** — preserves all vanilla and custom NBT data, entities, POIs, and unknown tags untouched
- **Safe native plugin** — compiled in safe Calx (`--safe-only`, fuel-metered) with all file I/O isolated to Calcite's managed storage handle

### How it works

Instead of recompressing and rewriting an entire chunk every time a few blocks change, Section Store stores a Zstd-compressed base plus lightweight section-level deltas. Unchanged sections are skipped during saves, and dead space is reclaimed automatically.

### Benchmarks

Measured on Linux x86-64 with `fsync` enabled (4 workers, 6 rotating rounds):

| Workload | Metric | Anvil (Deflate) | Anvil (LZ4) | **Section Store** | Speedup / Savings |
| --- | --- | ---: | ---: | ---: | --- |
| Fresh Overworld (1,024 chunks) | Repeated save | 327 ms | 270 ms | **53 ms** | **6.2x faster** than Deflate |
| Hermitcraft S10 (1,024 chunks) | Repeated save | 491 ms | 337 ms | **67 ms** | **7.3x faster** than Deflate |
| Hermitcraft S10 (1,024 chunks) | Warm read | 50 ms | 28 ms | **23 ms** | **2.1x faster** than Deflate |
| Hermitcraft S10 (1,024 chunks) | Disk size | 13.8 MB | 20.8 MB | **13.6 MB** | **35% smaller** than LZ4 |
| Calcite Worker Rig (256 chunks) | Disk size | 3.68 MB | 6.08 MB | **1.75 MB** | **2.1x smaller** than Deflate |

*(Batched flush numbers shown for Overworld/Hermitcraft; see the [GitHub repository](https://github.com/jvz-devx/calcite-section-store) for full methodology and unbatched numbers.)*

### Setup

1. Drop `section_store.calcite` into your server's `plugins/` folder and restart Calcite.
2. Select the `section_store:cnr` storage target when creating a world (for example via `world_create` with `storage = "section_store:cnr"`).
3. Chunks, entities, and POIs are stored under the world's managed `storage/section_store/` folder automatically.

> **Note:** Moving an existing Anvil world to Section Store requires converting the world rather than changing a setting in place.

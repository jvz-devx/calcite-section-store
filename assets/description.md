**Section Store** is a drop-in chunk storage backend for Calcite that replaces vanilla Anvil region files (`.mca`) with a smaller, crash-safe format (`.cnr`).

### At a glance

- **About 20% smaller on disk** than Anvil in our test on a Calcite server
- **Slower saves:** the same test took about 2.5x as long as Anvil to save edited chunks
- **Crash & power-cut safe** — atomic region commits with checksums keep your world intact if the server crashes or loses power mid-save
- **100% lossless** — preserves all vanilla and custom NBT data, entities, POIs, and unknown tags untouched
- **Safe native plugin** — compiled in safe Calx (`--safe-only`, fuel-metered) with all file I/O isolated to Calcite's managed storage handle

### How it works

Section Store keeps a Zstd-compressed base of each chunk. When the chunk changes, it stores a small patch against that base instead of the whole chunk. Space that is no longer used is reclaimed during play.

### Benchmarks

Version 0.2.4 on a Calcite server on Linux x86-64, in a world of 9,216 generated chunks. Each round of edits changed one block in each of 1,024 chunks.

| | Anvil | Section Store |
| --- | ---: | ---: |
| World size, freshly generated | 135 MB | **110 MB** |
| World size, after three rounds of edits | 149 MB | **120 MB** |
| Saving 1,024 edited chunks, world in memory | **0.2–0.3 s** | 0.5–0.7 s |
| Saving 1,024 edited chunks, world on disk | **0.7–0.8 s** | 1.7–1.9 s |

Pick it for the smaller world. If save speed matters more to you, stay with Anvil.

### Setup

1. Drop `section_store.calcite` into your server's `plugins/` folder and restart Calcite.
2. Select the `section_store:cnr` storage target when creating a world (for example via `world_create` with `storage = "section_store:cnr"`).
3. Chunks, entities, and POIs are stored under the world's managed `storage/section_store/` folder automatically.

> **Note:** Moving an existing Anvil world to Section Store requires converting the world rather than changing a setting in place.

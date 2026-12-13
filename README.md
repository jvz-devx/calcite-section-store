# calcite-section-store

Standalone `calcite_v1` native plugin implementing the `chunk_storage` provider (`PROVIDER_CHUNK_STORAGE = 1`) with section-level delta saves, single-file power-cut-atomic `.cnr` regions, and Zstd compression.

Built in pure safe Calx (`--plugin --release`, `--safe-only` + `--fuel`), blessing only `calcite.abi`.

## Format Overview (`.cnr` + CNB3)

- **Single-file region (`r.X.Z.cnr`):** Two alternating 37,120-byte root slots (`HEADER_SIZE = 74,240`), each protected by a 64-bit `XXH64` checksum and monotonic generation counter. New regions are written to `r.X.Z.cnr.pending-*.tmp`, synced, and atomically published with `rename_synced`.
- **Copy-on-write 256-byte extents:** Old extents referenced by the active root slot stay reserved until the inactive root slot is written and synced. Coalesced contiguous allocations collapse 128–1,024 chunk writes into 1–3 write syscalls per batch.
- **Section deltas (CSDL v2 / CNB3):** Each chunk stores an immutable Zstd-1 base plus at most one cumulative Zstd(-1) (or raw if <= 243 B) patch containing only modified sections and changed root fields. Unchanged sections emit a 1-byte `OP_SAME`. Base cache hits avoid disk reads on save; warm reads use zero-copy fused assembly.
- **Lossless NBT:** Preserves unknown tags, key ordering, and custom data verbatim. Supports both raw-NBT section mode (`mode = "nbt"`, fastest for the NBT plugin ABI) and binary-palette mode (`mode = "binary"`).

## Build, Test, and Package

```bash
# 1. Run unit, sector-reuse, corruption-fallback, and staged-flush tests with leak detection
CALX_LEAKS=1 calx tests/store_test.calx

# 2. Build the --safe-only native plugin and package dist/section_store.calcite
chmod +x tools/package.sh
./tools/package.sh

# 3. Exercise the compiled libsection_store.so through a real C calcite_v1 mock host
cc -O2 -I ../calcite/plugins/sdk/include tests/abi_host_test.c -ldl -o abi_host_test
./abi_host_test dist/libsection_store.so

# 4. Run offline CLI (import, export, check, or batched benchmark)
calx build --release tools/cli.calx -o section_store_cli
./section_store_cli bench /path/to/r.0.0.mca 6 4 5
```

## Notes for Calcite's `chunk_storage` Provider API

Building this plugin directly against `calcite_v1` surfaced four concrete things worth considering when wiring `chunk_storage` in Calcite:

1. **Persistent instance / state across calls:** `std.plugin.Heap.run` resets plugin memory after every `on_call`. A `--safe-only` storage plugin therefore cannot retain open `std.fs.File` handles, an in-memory `BaseCache`, or an in-memory write-staging queue across `save`/`load`/`flush` calls (this plugin falls back to a `.stage.bin` append log in the ABI wrapper). Running `chunk_storage` in a persistent `std.plugin.Instance` (or passing an opaque state handle) removes reopen overhead and unlocks the full zero-disk-read delta path.
2. **Dimension / world directory identity:** When claiming target `""` (all worlds), `load`/`save`/`flush` payloads do not carry a world handle or dimension storage path. Passing either a world handle or per-world claim handle + world data path avoids requiring plugins to hardcode `dimensions = [...]` in config.
3. **Chunk deletion op:** `chunk_storage` currently defines `load (0)`, `save (1)`, and `flush (2)`. Adding a `delete / clear (3)` op (or defining empty NBT on `save` as delete) lets worlds trim or regenerate chunks cleanly.
4. **Optional batch / pre-indexed fast path:** A `save_batch` op (or optional section offsets on `save`) avoids re-scanning NBT on save when Calcite's chunk serializer already knows each section's byte boundary.

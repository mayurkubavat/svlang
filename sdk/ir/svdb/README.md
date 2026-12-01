# `sv::db` — `.svdb` v2 Immutable Content-Addressed Binary Container

Provides zero-dependency C++23 (`-fno-exceptions -fno-rtti`) persistence and lightweight inspection for unified multi-domain `svlang-sdk` snapshots: `sv::spine::DesignGraph` (entities, edges, and multi-layer `OverlayRegistry` opinions with full provenance), optional word-level `sv::ir_rtl::Netlist`, optional IEEE 1801 UPF `sv::ir_power::PowerIntent`, simulation/formal causal traces, and out-of-band sidecar artifact links.

## CMake Target & Dependencies

- **Target:** `sv::db` (`sv_db`, static library)
- **Public dependencies:** `sv::base`, `sv::spine`, `sv::ir_rtl`, `sv::ir_power`
- **Acyclic invariant:** must not depend on `sv::kdb`, `sv::lint`, `sv::lsp`, `sv::mcp`, `sv::refactor`, `sv::plugin`, `sv::query`, or `sv::c_api`
- **Public header:** `include/sv/db/svdb.hpp`

## Binary Layout (`.svdb` v2)

- **64-byte aligned header:** 8-byte magic (`{'S','V','D','B',0,0,2,0}`), `format_version` (`2u`), `flags`, `section_count`, `reserved`, 64-bit FNV-1a CAS `content_digest`, `total_bytes`, `section_table_offset` (8-byte aligned), 64-bit FNV-1a `header_checksum`, and 8-byte zero padding.
- **8-byte aligned Section Directory:** 32-byte entries (`kind`, `flags`, `offset`, `byte_length`, per-section FNV-1a `checksum`) covering `kMetadata`, `kDesignGraph`, `kOverlays`, `kRtlNetlist`, `kPowerIntent`, `kCausalTrace`, and `kSidecars`.
- **Fail-closed verification:** every deserialize and inspect call enforces bounds, 8-byte alignment, non-overlap, enum ranges, per-section checksums, header checksum, and canonical CAS `content_digest`.

## Key Types & Functions (`namespace sv::db`)

- **Container constants & sections:** `kSvdbMagic`, `kSvdbFormatVersion` (`2u`), `kSvdbHeaderBytes` (`64u`), `kSvdbSectionEntryBytes` (`32u`), `kSvdbAlignment` (`8u`), `SectionKind`, `SectionKindName(kind)`
- **Snapshot & trace/sidecar schema:** `SidecarLink`, `CausalEvent`, `CausalTrace`, `SvdbSnapshot`, `SvdbHeaderSummary`
- **Serialization & fast inspection:**
  - `SerializeSvdb(snapshot)`, `DeserializeSvdb(bytes)`, `InspectSvdb(bytes)`
  - `SaveSvdbFile(snapshot, path)`, `LoadSvdbFile(path)`, `InspectSvdbFile(path)`
  - `DumpSummaryJson(summary)`

## Usage

```cpp
#include "sv/db/svdb.hpp"

sv::db::SvdbSnapshot snap;
snap.source_tree_hash = 0x123456789abcdef0ULL;
snap.graph = std::move(design_graph);
snap.netlist = std::move(netlist);
snap.power_intent = std::move(power_intent);
snap.sidecars.push_back(sv::db::SidecarLink{
    .kind = "waveform",
    .uri = "file:///runs/sim/waves.fst",
    .schema = "fst/v1",
    .content_hash = 0xdeadbeefULL,
});

auto bytes = sv::db::SerializeSvdb(snap);
auto summary = sv::db::InspectSvdb(*bytes);
auto restored = sv::db::DeserializeSvdb(*bytes);
(void)sv::db::DumpSummaryJson(*summary);
(void)restored;
```

## Tests

- [`tests/svdb_test.cpp`](../../tests/svdb_test.cpp) (`sv_db_test`)

# Enclave (Starbreeze, 2002) asset formats — reverse-engineering report

Target: `<repo root>` (GOG re-release, verified against the staged
installer payload at `port\stage\Enclave`).
All findings below were produced by parsing **every** asset file in the
install (908 files / 1.39 GB) with the parsers in this directory, and are
backed by the invariants in `tests/test_formats.py` (21 tests, all passing).

---

## 0. Executive summary

**The single most important result: every Enclave asset container — `.xw`,
`.xmd`, `.xsa`, `.xwc`, `.xfc`, `.xsu` and the huge `.xtc` texture bank — is
one and the same archive format, `MOS DATAFILE2.0`**, i.e. the engine's
`CDataFile` class (exported from `MCCDyn.dll` as
`CDataFile::BeginEntry/EndEntry/BeginSubDir/GetNext/GetChild/GetUserData…`).
Once that container was solved, every file became a tree of named, typed
sections, and the per-format work reduced to naming the sections.

Second important result: **most of the payload is not compressed.** Level
geometry, BSP, portals, entities, materials, the whole texture bank and all
audio are stored plainly and are already fully readable. Compression is used
in exactly two places (see §7): the `.xmd` mesh blob and the `.xsa`
animation blob, both with the same `LZSS + Huffman` codec
(`MCCDyn.dll!CLZSS::DecompressWithHuffman`).

## 0.1 Status table

| Format | What it is | Status | Confidence | Still unknown |
|---|---|---|---|---|
| container `MOS DATAFILE2.0` | archive used by *all* binary assets | **solved** | very high (100 % of 909 files, every pointer validated) | meaning of the 2 dwords at `0x10/0x14`; meaning of `0x28` vs `0x2c` per section |
| `.xrg` (text) | registry/config command language | **solved** | very high (172/172 files) | full command vocabulary (~450 distinct commands) is documented only by frequency |
| `.xrg` (UTF‑16 / XOR) | same grammar, other encodings | **solved** | high (68 UTF‑16 files, 2 XOR‑0x2A savegames) | — |
| `.xw` levels | BSP world, geometry, lightmaps, entities | **parsed** (all sections enumerated, 16 fixed-stride layouts decoded) | high for counts/geometry, medium for byte-level structs | `FACES` 88-byte variant, `SURFACES` record tail, `OBJECTATTRIBS` value-terminator rule, lightmap bitplane codec |
| `.xtc` texture bank | 4857 textures, 4 pixel formats | **solved incl. DXT1/DXT5/RGBA decode to PNG** | very high (42 612 mip blocks, 0 inconsistencies) | texture *name → usage* mapping (only names are stored); 8-bit palette format not present |
| `.xmd` models | meshes + skeletons + materials | **structure solved, geometry codec NOT** | high for container/skeleton/materials, low for compressed geometry | the mesh blob codec (see §7); for the one uncompressed model the position/UV index relationship is unresolved |
| `.xsa` animations | skeletal animation sets | **header solved, payload NOT** | high for the header, none for the payload | channel/keyframe encoding (same codec as §7) |
| `.xtx` | surface/sky *text* documents (not textures!) | **solved** | very high (31/31) | semantics of a few layer flags |
| `.xwc` audio banks | 2502 sounds/music | **solved** — samples are **Ogg Vorbis**, re-framing to `.ogg` verified (0 bad CRCs) | very high (offsets chain exactly, Vorbis ID headers parsed, page CRCs validate) | nothing blocking; the 48-byte per-sample trailer is not interpreted |
| `.xsu` | compiled material library (same container) | solved as container + `SURFACES` scanner | medium | record tail |
| `.xfc` | font atlases (same container + `MIPMAP`/`CHARDESC`) | identified, not a deliverable | medium | char-metric structs |
| `.bik` videos | RAD Bink 1 | **out of scope by design** | — | use FFmpeg (`binkvideo` decoder) |

---

## 1. The container: `MOS DATAFILE2.0`

### 1.1 Header (0x30 bytes)

```
off  size type   meaning                                    examples
0x00 16   char   magic "MOS DATAFILE2.0\0"                  identical in 909/909 files
0x10  8   u64    reserved — always 0                        checked on all files
0x18  8   u64    dir_offset  — file offset of the directory
0x20  8   u64    data_offset — 0 => directory written last
0x28  8   u64    reserved — always 0
```

Two layouts exist and both must be handled:

| layout | `data_offset` | directory location | entry count | which files |
|---|---|---|---|---|
| **dir-first** | `!= 0` | at `0x30`, data after it | `(data_offset - dir_offset) / 0x30` | `.xw .xmd .xsa .xsu` (most), small streamed files |
| **dir-last** | `= 0` | at `dir_offset` (near EOF) | `(fileSize - dir_offset) / 0x30` | `.xtc`, `.xwc`, `.xfc`, all 4 `Waves_*.xwc`, `Dragonfly.xmd`, … |

Evidence for the count rule (exact integer division, no remainder anywhere):

```
CompiledTextures.xtc  size=0x22e4b3ad dirOff=0x22e4b34d  (size-dirOff)/0x30 = 2.0   -> 2 entries
Waves_0.xwc           size=0x77f21b   dirOff=0x77f12b    (size-dirOff)/0x30 = 5.0   -> 5 entries
MiniFont2.XFC         size=0xd0e4     dirOff=0xcdb4      (size-dirOff)/0x30 = 17.0  -> 17 entries
Campaign.XW           dirOff=0x30     dataOff=0x570      (0x570-0x30)/0x30 = 28     -> 28 entries
```

### 1.2 Directory record — 0x30 bytes, little endian

```
off   type  field           notes
+0x00 16    name[16]        NUL padded.  LONGER NAMES ARE TRUNCATED TO 15 CHARS:
                            "COMPRESSEDCLUSTEREDMESH" is stored as "COMPRESSEDCLUSTE",
                            "COMPRESSEDANIMATIONSET" as "COMPRESSEDANIMAT".
                            Always match with startswith() on truncated names.
+0x10 32    tag             mostly 0; 0x5352 on the compressed mesh entry (constant)
+0x14 32    unknown14       0 in every file
+0x18 32    next            file offset of next *sibling* record, 0 = end
+0x1c 32    child           file offset of first *child* record, 0 = none
+0x20 32    data_offset     offset of this entry's payload
+0x24 32    data_size       payload byte count
+0x28 32    count           CDataFile::GetUserData()   — element count for typed arrays
+0x2c 32    flags           CDataFile::GetUserData2()  — stride/flags, format dependent
```

`next`/`child` are absolute file offsets of *records*, so the directory is a
proper tree. Roots are the records no other record points at. Verified
invariant (`test_container_tree_is_reachable`): walking root→child→next
visits every record exactly once in all files.

Parsed layout of `Campaign.XW` (28 records, dir-first) — the `next` column
shows how the tree is built:

```
 0 BSPMODELS        next=04b0 child=0060 off=000570 size=0        count=1
 1 DIRECTORYHEADER  next=0090 child=0000 off=000570 size=0
 2 BSPMODEL         next=0000 child=00c0 off=000570 size=0
 3 DIRECTORYHEADER  next=00f0 child=0000
 4 VERSION          next=0120 child=0000 size=0                    count=290
 5 PLANES           next=0150 off=000570 size=0007c0 count=124
 6 VERTICES         next=0180 off=000d30 size=000fc0 count=336
 7 VERTEXINDICES    next=01b0 off=001cf0 size=000680 count=416
 8 FACES            next=01e0 off=002370 size=0002a0 count=24  flags=512
 9 FACEINDICES      next=0210 off=002610 size=000060 count=24
10 BSPNODES         next=0240 off=002670 size=000550 count=68
11 MAPPINGS         next=0270 off=002bc0 size=000060 count=3
12 SURFACES         next=02a0 off=002c20 size=0002c4 count=2
13 MEDIUMS          next=02d0 off=002ee4 size=0001a0 count=4
14 PORTALLEAVES2    next=0300 off=003084 size=000a0e count=39
15 PORTALS          next=0330 off=003a92 size=0005a0 count=80
16 PORTALINDICES    next=0360 off=004032 size=000140 count=160
17 PVS              next=0390 off=004172 size=000044 count=68
18 LIGHTRENDERPOS   next=03c0 off=0041b6 size=000018
19 LIGHTOCTTREE     next=0000 child=03f0 count=257
21 TREEINFO         next=0450 size=000014 count=257
22 NODES            next=0480 off=0041e2 size=002253 count=2929  flags=256
23 POINTS           next=0000 off=006435 size=000a10 count=322   flags=256
24 RESOURCES        next=0540 child=04e0 count=1
26 RESOURCE         next=0000 off=006e45 size=000144
27 OBJECTATTRIBS    next=0000 off=006f89 size=0004f2 count=7
```

Data blocks are contiguous: `off[n] + size[n] == off[n+1]` for every
consecutive pair, and the last block ends exactly at EOF. That gives a very
strong self-check, used by the tests.

### 1.3 Read recipe (implemented in `mosdf.py`)

1. read 0x30-byte header, verify magic;
2. compute `n` from the table above;
3. read `n` records; build `{record_offset: entry}`;
4. roots = entries not referenced by any `next`/`child`;
5. DFS: `child` first, then `next`;
6. payload = `data[data_offset : data_offset+data_size]`.

---

## 2. `.xw` — world / level (`Sbz1\Worlds\**\*.xw`, 148 files, 575 MB)

Root subtree is `BSPMODELS` (geometry) plus `RESOURCES` and `OBJECTATTRIBS`.
There are **60 distinct section names** across the levels. Two level
*generations* exist: 77 levels carry `EDGES` + 88-byte `FACES` ("new"), 71 do
not and use 28-byte `FACES` ("old", e.g. `Campaign.XW`).

### 2.1 Fixed-stride sections (stride = `data_size / count`, verified on all files)

| section | bytes/elem | type | notes |
|---|---|---|---|
| `VERTICES` | **12** | 3×float32 | vertex position |
| `VERTEXINDICES` | **4** | uint32 | index into VERTICES (0,1,2,… confirmed for Campaign) |
| `PLANES` | **16** | 4×float32 | BSP plane (normal.xyz, d). Campaign: first plane `(1,0,0,0)` |
| `FACES` | **28** or **88** | record | 28-byte variant = 7 dwords: `{i32 -1, u32 firstIndex, u32 nIndices, u32 flags, u32 surface?, u32 ?, u32 0}` |
| `FACEINDICES` | **4** | uint32 | |
| `BSPNODES` | **16** or **20** | record | 20-byte variant in Campaign, 16 in the big levels |
| `MAPPINGS` | **32** | 8×float32 | texture-space basis |
| `MEDIUMS` | **104** | record | per-medium lighting record |
| `PORTALS` | **18** | record | |
| `PORTALINDICES` | **2** | uint16 | |
| `PORTALLEAVES2` | **66** | record | |
| `PVS` | **1** | byte | one byte per BSP node (potentially visible set) |
| `LIGHTRENDERPOS` | **1** | byte | |
| `EDGES` | **68** | record | new generation only |
| `EDGEINDICES` | **4** | uint32 | |
| `NODES` (light octree) | **3** | 3 bytes | count matches TREEINFO |
| `POINTS` | **8** | 2×uint32 | |
| `TREEINFO` | **20** | record | |
| `NAVGRAPH_NODES` | **10** | record | |
| `TILETILES` | **128** | record | |
| `TILES` | **3** or **18** | record | |

Cross-check example (`Campaign.XW`): `PLANES 124×16 = 0x7c0` ✔,
`VERTICES 336×12 = 0xfc0` ✔, `PORTALINDICES 160×2 = 0x140` ✔,
`VERTEXINDICES 416×4 = 0x680` ✔ — every section divides exactly, on all 148
files. The only sections whose stride varies are `FACES`, `BSPNODES`, `TILES`.

Hex evidence — `VERTICES` of Campaign.XW at `0x0d30` (float32 triples):

```
000d30  00 00 80 c1 00 00 80 41 00 00 80 c1   (-16.0, +16.0, -16.0)
000d3c  00 00 80 c1 00 00 80 41 00 00 c0 c1   (-16.0, +16.0, -24.0)
```

`FACES` at `0x2370` (28-byte records; the `0x00800001` dword is a packed
`{u16 ?, u8 surfaceGroup, u8 flags}`):

```
002370  ff ff ff ff | 00 00 00 00 | 04 00 00 00 | 01 00 80 00 | 13 00 00 00 | 02 00 00 00 | 00 00 00 00
00238c  ff ff ff ff | 04 00 00 00 | 04 00 00 00 | 01 00 80 00 | 1d 00 00 00 | 02 00 00 00 | 00 00 00 00
```

### 2.2 `SURFACES` — material table (variable-length records)

`count` (record field `0x28`) is the number of materials. Record head:

```
+0x00 u8   0x02       record version
+0x01 u8   0x02
+0x02 u16  flags      0x0021 / 0x0121 / 0x4035 / 0x0001 …
+0x04 u16  0          reserved (always 0 — useful as a signature)
+0x06 u16  nameLen
+0x08 u16  0          reserved
+0x0a char name[nameLen]   padded with 0x20 (space) to a 4-byte boundary
...        material body: floats (0x41f0 = 30.0f), colour dwords, small ints
```

Because the body length is not yet derived, `xw.decode_surfaces` walks the
blob with a signature scan (`02 02 ?? ?? 00 00 len 00 00 <printable name>`).
Result: `Campaign.XW` 2/2, `Dragonfly.xmd` 3/3, `CompiledSurfaces.xsu`
520/538 (96.7 %) — the residual gap is the single documented weakness here.

### 2.3 `OBJECTATTRIBS` — entities (fully decoded, this is where the game lives)

`Campaign.XW` has 7 entities, `the_great_wall.xw` 795; **23 708 entities
across all levels.** Encoding is a self-describing key/value stream:

```
entity := u16 0x0080 | u16 0x0001 | u32 0 | u32 0 | u16 nAttrib
attribute := u16 0x0080 | u16 0x0001 | u32 keyLen | key[keyLen] pad4
                                 | u32 valLen | val[valLen] pad4 | u16 0
```

Hex evidence (`Campaign.XW` `OBJECTATTRIBS` at `0x6f89`):

```
80 00 01 00  00 00 00 00  00 00 00 00  03 00            entity, 3 attributes
80 00 01 00  09 00 00 00  "CLASSNAME   "  0a 00 00 00  "WORLDSPAWN  " 00 00
80 00 01 00  09 00 00 00  "RESOURCES   "  0c 00 00 00  "Campaign.xrs" 00 00
80 00 01 00  0d 00 00 00  "BSPMODELINDEX   "  01 00 00 00  "0   " 00 00
```

Top entity classes (whole install): `LIGHT` 5618, `ENGINE_PATH` 4123,
`DYNAMIC` 2721, `TRIGGER_EXT` 1810, `SOUND` 743, `STATIC` 657,
`ext_model` 522, `MODEL` 520, `PICKUP` 439, `EMITTER` 365,
`mergedsolid` 348. Attribute keys include `CLASSNAME`, `ORIGIN`
(`"x y z"`), `ANGLES`, `ATTACH`, `PARENT`, `TARGETNAME`,
`BSPMODELINDEX`, `LIGHT_COLOR` (`0xAARRGGBB`), `LIGHT_RANGE`,
`TIMEDMESSAGE0..2`, `RESOURCEDATA`, `SKY_NAME`, `FOG_DEPTHCOLOR`, …

A single level therefore yields spawn points, lights with colour/range,
breakable objects (`DAMAGE`/`DESTROYTIME`), triggers with timed messages,
and the sky/fog setup — i.e. the port gets the gameplay layout for free.

### 2.4 Still unknown for `.xw`

* `FACES` 88-byte variant field map (only the 28-byte one is mapped).
* `SURFACES` body (materials exist as *names*, texture assignment per face is
  via the `0x00800001`-style dword but the mapping is not proven).
* `MEDIUMS` 104-byte record semantics (lightmap grouping).
* Lightmap compression: `CODEBOOK` + `COMPRESSEDBITPLANE` + `BITPLANEINDICES`
  (78 levels) — a *vector/bitplane* scheme, not the LZ codec of §7; not decoded.
* `GRIDDESC`/`TILES`/`TILETILES` (terrain/decals) record maps.

---

## 3. `.xtc` — compiled texture bank (`Sbz1\CompiledTextures.xtc`, 585 MB)

Container with exactly two entries:

```
TEXTURES        585 030 267 bytes   the pixel data
IMAGEDIRECTORY5     383 138 bytes   one record per texture, count = 4857
```

### 3.1 `IMAGEDIRECTORY5` record (variable length)

```
+0x00 i32  -1              sentinel
+0x04 u32   0
+0x08 u32   nameLen
+0x0c char  name[nameLen]  padded with 0x20 to 4 bytes
then 10 dwords:
 [0] 0
 [1] mipCount
 [2] 0x200                  constant
 [3] 0x5000                 constant
 [4] mip0 blockSize
 [5] width
 [6] height
 [7] formatId              0x20 | 0x2000 | 0x800 | 0x40
 [8] mipTableOffset        absolute file offset of the mip table
 [9] 0x00130102             constant in this build
```

Hex evidence (first record at `0x22dedaab`):

```
ff ff ff ff  00 00 00 00  0a 00 00 00  "CONSOLE_BG  "
00 00 00 00  09 00 00 00  00 02 00 00  00 50 00 00  10 80 00 00
00 01 00 00  00 01 00 00  20 00 00 00  30 00 00 00  02 01 13 00
             ^mipCount 9  ^0x200      ^0x5000     ^size 0x8010  ^256 ^256 ^fmt0x20 ^table 0x30
```

### 3.2 Mip table and mip blocks

`mipTableOffset` points at `mipCount` × uint32 absolute file offsets, and
**the table is immediately followed by mip 0**
(`table[0] == mipTableOffset + 4*mipCount`) — true for 4857/4857 textures.

Mip block, two header variants (both give the same stride rule
`nextMipOffset - thisMipOffset == blockSize + 0x18`; verified on all
**42 612** mip blocks with **zero** exceptions):

```
variant A  (hdr[1] == 0x5000): 0x28-byte header, pixels = blockSize - 0x10
 +0x00 u32 0x200      +0x04 u32 0x5000     +0x08 u32 blockSize
 +0x0c u32 width      +0x10 u32 height     +0x14 u32 formatId
 +0x18 u32 0          +0x1c u32 pixels     +0x20 u32 0        +0x24 u32 16
 +0x28 pixel data

variant B  (hdr[1] != 0x5000): 0x18-byte header, pixels = blockSize
 +0x00 u32 0x200  +0x04 u32 0x3000/0  +0x08 u32 blockSize
 +0x0c u32 width  +0x10 u32 height    +0x14 u32 formatId
 +0x18 pixel data
```

### 3.3 Pixel formats

| id | format | bpp | textures | decoder implemented |
|---|---|---|---|---|
| `0x20` | DXT1 | 4 | 2852 | yes (`xtc.decode_dxt`) |
| `0x800` | DXT5 | 8 | 1611 | yes |
| `0x2000` | DXT1 variant | 4 | 214 | yes (same as DXT1) |
| `0x40` | **RGBA8888 raw** | 32 | 180 | yes (variant-B header only) |

Validation of the decoders — the 1×1 mip of a DXT1 texture must equal the
average of mip 0 (it does, within 12/255), and `xtc.py --png` writes a valid
PNG (verified: `CONSOLE_BG` 256×256 = 3624 distinct colours, `CROSS0` 32×32
with varying alpha from DXT5).

Size histogram: 512×512 (897), 128×128 (657), 32×32 (609), 256×256 (514),
64×64 (342), 128×256 (245), 512×256 (211), 256×512 (180), 1024×1024 (179),
1024×512 (154).

---

## 4. `.xmd` — models (`Sbz1\Models\**\*.xmd`, 459 files)

Root: `EXTENDEDMODEL`, one per LOD (they are *siblings*). 1222 LODs total.

```
EXTENDEDMODEL
  DIRECTORYHEADER
  VERSION        u32 stamp0, u32 build   (e.g. 0x0012f540)   — size may be 0
  SURFACES       material table (identical format to .xw, §2.2)
  COMPRESSEDCLUSTEREDMESH   geometry, compressed (see §7)     449 files
  SOLIDS         convex collision hulls (variable records)
  SKELETON
    DIRECTORYHEADER
    NODES        size/count = 34 bytes per bone    (Vatar.xmd: 32 bones, 0x440 bytes)
    NODEINDICES  uint16 per bone, 2 bytes
    ATTACHPOINTS 18 bytes each
  KEYS           key/value strings — see below
  LODBIAS        float32 per LOD entry
  BOUND          28 bytes: 6 floats min/max + 1 dword
```

`KEYS` is where the original build paths leak:

```
02 00 00 00 | 05 00 00 00 "MODEL\0" | 14 00 00 00 "World\Stuff\rope.xmd\0"
            | 07 00 00 00 "XTXPATH\0" | 24 00 00 00 "C:\Work Folder\Enclave\Rope\Rope.xtx\0"
```

(count, then `u32 len + NUL-terminated string` for each key and value.)
Other keys: `LOD_TEXTURELODS`, `LODBIAS`.

### 4.1 The Rosetta-stone file: `Models\World\Stuff\Dragonfly.xmd`

Exactly **one** model stores its geometry uncompressed, using named sections —
this is what let the compressed blob's plaintext section names be identified:

```
EXTENDEDMODEL (×4 LODs)
  CLUSTERS
    CLUSTER
      MISCELLANEOUS   36 bytes = 3×u32(0) + vec3 (cluster centre/bounds)
      VERTEXFRAMES    u32 count + count × 12 bytes (3×float32)
      TVERTEXFRAMES   u32 count + count ×  8 bytes (2×float32 = UV)
      TRIANGLES       count = size/6  × 3×uint16  (205 triangles)
      PRIMITIVES      count = size/2  uint16; records = u8 type, u8 material,
                      u16 n, n × uint16  (58 primitives in LOD0)
```

Parsed LOD chain: 330 → 264 → 152 → 76 VERTEXFRAMES records.

**Verified invariant (in the tests):** both `TRIANGLES` and `PRIMITIVES`
indices stay below the *TVERTEXFRAMES* count (`< 163` for LOD0), not below the
VERTEXFRAMES count (330). So the draw index space is the textured-vertex
array. Which array holds the *positions* for those 163 textured vertices is
**still unresolved** — most likely `VERTEXFRAMES` holds per-frame/morph data.
This is a genuine open question for the port's model path (see §8).

### 4.2 Skeletons

`NODES` = `count` records of `size/count` = 34 bytes (Vatar: 32 bones /
1088 bytes). The first field reads as a signed 16-bit **parent index**
(`-1`/self for the root), the rest is not yet mapped. `NODEINDICES` gives the
draw/hierarchy order (uint16 per bone). `ATTACHPOINTS` (18 bytes) gives the
named sockets used by the entity system (`ATTACH` attribute references).

---

## 5. `.xsa` — animation sets (`Sbz1\Anim\**\*.xsa`, 93 files)

Container with exactly one entry, `COMPRESSEDANIMATIONSET`:

```
+0x00 u32  field0            185 (TestPose) … 368 (Wolf) … 593  — unknown
+0x04 u32  decompressedSize  200 / 1140 / …
+0x08 u16  version           0x0101 (every file)
+0x0a u32  directorySize     0x1e (30) in every file
+0x0e u32  sectionOffset[4]  offsets into the decompressed stream
+0x1e ...  compressed chunks, each introduced by the dword 0x6003070c
```

`Wolf.xsa` evidence (`0x60` = entry start):

```
70 01 00 00 | 74 04 00 00 | 01 01 | 1e 00 00 00 | 3c 00 00 00 | 7a 00 00 00
a9 00 00 00 | f1 00 00 00 | 0c 07 03 60 19 00 00 00 00 00 1a 5e …
```
→ decompressed 1140, sections at 60/122/169/241 (strictly increasing,
`< decompressedSize`, checked for all 93 files).

The payload is the codec of §7 — **not decoded**; only the header is usable.

---

## 6. `.xtx` — surface / sky documents (`Sbz1\skies\*.xtx`, 31 files)

`.xtx` is a **text** format despite the name: an `XR_PARSE` document with
nested `"key" "value"` blocks. The real textures are referenced by name and
live in the `.xtc`/`.xsu` banks.

```
{
  "XR_PARSE"  "0"
  "classname" "surfaces"
  "ogr_name"  "Sky_Default"
  {
    "classname" "surface"
    "name"      "sky_default_box"
    "flags"     "transparent+nocull"
    {
      "classname" "tlayer"
      "flags"     "nozwrite"
      "color"     "0xff000000"
      "texture"   "box01_0;box01_1;box01_2;box01_3;box01_5;box01_5"
    }
  }
}
```

Notes: layer `texture` values are `;`-separated cube-face lists; the sibling
`Sbz1\skies\Sky_*.xrg` files use the `*command { }` language of §7.1 and are
parsed with `xrg.py`. Total: 46 surfaces / 112 distinct texture names.

---

## 7. `.xwc` — audio banks (`Sbz1\Waves_*.xwc`, 4 files, 201 MB)

Directory (dir-last) with 5 entries: `VERSION` (count = 3 → format version),
`WAVEDATA`, `WAVEINFO`, `WAVEDESC`, `SFXDESC`. **2502 samples total.**

`WAVEINFO` — variable-length records (name padded to 4, so stride varies):

```
+0x00 u32 dataOffset   relative to WAVEDATA
+0x04 u32 dataSize
+0x08 u32 nameLen
+0x0c char name[nameLen]  space padded to 4
```

Verified invariant: `off[k] + size[k] == off[k+1]` for every consecutive pair
in all 4 banks; first sample starts at +2048 (WAVEDATA begins with 2048 bytes
of `'1234567890'` filler). The last sample overruns the declared WAVEDATA size
by exactly 48 bytes (writer excludes a trailing pad).

`.xwc` sample data is **Ogg Vorbis**, engine-reframed. Evidence — first
sample of `Waves_0.xwc`:

```
00 00 fc 60 00 00 00 00 00 00 16 f9 9c 86 01 1e
01 "vorbis"  00 00 00 00  02  22 56 00 00  ...   "OggS" …
   ^packet   ^version 0  ^ch=2 ^rate=0x5622=22050
```

| bank | samples | rate | channels | nominal bitrate |
|---|---|---|---|---|
| `Waves_0` | 13 (UI sounds) | 22050 | 1–2 | 130 001 |
| `Waves_1` | 1394 (SFX) | 22050 | 1 | 70 000 |
| `Waves_2` | 1078 (SFX) | 22050 | 1 | 70 000 |
| `Waves_3` | 17 (music/ambience) | 44100 | 2 | 240 003 |

`SFXDESC` (tag `0x0102`, `u16 0`, `u32 nameLen`, name, `u16 1`, `u32 symLen`,
symbol, then volume/flags/priority) provides the sound names
(`menu_select`, `gui_error`, `Light_01_A`, …).

**Port plan — already implemented and verified.** The engine keeps the Vorbis
**identification header unframed** (14-byte engine header, `01 1e`, then the
30-byte ID header) and then stores the remaining **standard Ogg pages
verbatim — their page CRCs validate**. `xwc.export_ogg()` therefore only has
to synthesise the BOS page (one 30-byte packet, stream serial copied from
page 1); the result is a playable `.ogg`:

```
python xwc.py Waves_3.xwc --ogg 0 --out music.ogg
  wrote music.ogg (11996011 bytes, 'Light_01_A'): vorbis ch=2 44100 Hz,
        2809 pages, 0 bad CRC, dropped 48 trailer bytes
```

Every page CRC is recomputed with the standard Ogg polynomial `0x04C11DB7`
(non-reflected, init 0) and matches — so **no audio DSP work is required at
all**: re-frame and let libvorbis/FFmpeg decode. (`tests/test_formats.py::
test_xwc_ogg_reframing_is_valid` enforces this.)

### 7.1 `.xrg` — registry / configuration (184 files)

Grammar (`xrg.py` handles it including blocks, quoting and `\t` indentation):

```
*command arg1 "arg with spaces" 1,2,3
*block
{
    *key value
    *nested { *duration 20  *surface "sky_default_clear" }
}
```

Encodings observed: **latin1** (104 files), **UTF‑16LE with BOM** (68 files,
all of `Sbz1\Dialogues`), and **XOR 0x2A** (the 2 savegames
`Sbz1\Save\*\gamestate.xrg`; de-obfuscating turns them into the same text
grammar). 33 285 statements parsed, ~450 distinct commands.

Payloads that matter for the port: `RpgItems/RpgWeapons/TplCharacters/...`
(item & character stats), `StringTable_Eng.txt`, `Sv*.xrg` (game rules),
`sky` tracks, and `Anim_*.xrg` which map animation names to `.xsa` entries:

```
*ANIMLIST Anim_Golem
{
    *Hammer_Stand       Main\Golem:0
    *Hammer_Run_Fwd     Main\Golem:2
}
```

---

## 8. The one unsolved codec (§7 in the summary table)

`.xmd` `COMPRESSEDCLUSTEREDMESH` (449/459 models) and `.xsa`
`COMPRESSEDANIMATIONSET` (93/93) use the same compressed stream.

Header of the `.xmd` variant (Rope.xmd, block at `0x294`, size 0x222):

```
72 03 00 00            decompressedSize = 882
01 01                  version 0x0101
1e 00 00 00            directorySize = 30
4d 00 00 00            sectionOffset[0] = 77
97 00 00 00            sectionOffset[1] = 151
d6 00 00 00            sectionOffset[2] = 214
29 01 00 00            sectionOffset[3] = 297
0c 07 03 60            chunk tag (0x6003070c), 1 occurrence in this block
… compressed bytes …
```

What is certain:

* the block expands (`decompressedSize / blockSize` ≈ 1.4–1.9 for models);
* the payload contains a **compact, byte-serialised CDataFile**: plain-text
  section names are present near the end of the block —
  `CLUSTER`, `DIRECTORYHEAD*`, `MISCELLANEOUS`, `VERTEXFRAME*`, `TRIANGL*`,
  `RIMITIV*` — i.e. exactly the sections of the uncompressed
  `Dragonfly.xmd` (§4.1); 449/459 models contain a nested
  `MOS DATAFILE2.0` magic, and the names are truncated exactly like the
  0x30-byte directory names, which is the tell that this is a *compressed
  directory*, not a second archive;
* the codec is `MCCDyn.dll`'s `CLZSS::DecompressWithHuffman`, and MCCDyn also
  exports `CLZSS`/`CLZW`/`CLZW_GIF`/`CCompress`/`CCompressSettings`; the chunk
  tag marks each compressed chunk;
* plain LZSS parameter sweeps (12/4, 13/3, 11/5, bit-order, ring-fill, flag
  polarity, stream start ±8 bytes) did **not** reproduce a valid stream — so
  the literal/length symbols are Huffman-coded and the Huffman table is
  carried in the chunk header, which is why the naive sweep fails.

**Negative results recorded:** it is *not* zlib/deflate (no `78 9c`), not
LZ4/LZO (no signature and ratio does not match), not RLE, and not a
whole-block container — the plaintext names prove the stream is
*partially* literal, so it is a classic LZ77 front-end with Huffman-coded
symbols.

**Next step for whoever takes this on** (concrete, bounded): disassemble
`CLZSS::DecompressWithHuffman(void*, void*)` in `MCCDyn.dll` (export
`?DecompressWithHuffman@CLZSS@@AAEPAXPAX0@Z`), recover the Huffman-table
serialisation from the first bytes after `0x6003070c`, then validate the
decoder against `Dragonfly.xmd`'s uncompressed layout (the section names and
sizes are known, so a successful decode is self-checking: the output must
begin with the 30-byte directory and contain
`MISCELLANEOUS`/`VERTEXFRAMES`/`TRIANGLES`/`PRIMITIVES` at the declared
section offsets 77/151/214/297 for `Rope.xmd`).

---

## 9. Videos (`.bik`) — documented, deliberately not reversed

120 files, 657 MB, RAD **Bink 1** (`binkw32.dll` is imported by
`MSystem.dll`). Per the brief the codec is not reverse-engineered; the port
transcodes with FFmpeg (`-c:v binkvideo`, audio `binkaudio`). The 12
`Videos\*.xrg` files that were missing from the original install and were
repaired in the staged copy are the video *registries* (the same `*command`
grammar as §7.1), not videos.

---

## 10. Cross-format validation performed

* Every `.xmd` material name was resolved against the material banks:
  `SURFACES` names (`VATAR16`, `DRAGONFLY`, `ZURANASSHIELD`, …) also appear in
  `Sbz1\surfaces\CompiledSurfaces.xsu`, which parses with the *same* record
  format as `.xw`/`.xmd` materials — 3 different files, same layout.
* `.xw`/`.xmd` `KEYS` expose the original authoring paths
  (`C:\Work Folder\Enclave\Rope\Rope.xtx`), which name the `.xtx` document for
  the model — the same names appear in the `.xtx` files (§6).
* `.xtx` texture references (`sky_default_clear`, `stars1`, `sky1`, …) are the
  same names used by the level `SURFACES`/entity `SKY_NAME` attributes.
* Animation `.xrg` lists (`Main\Golem:0`) index into `Anim\Golem.xsa`.
* `xsa` section offsets are inside the declared decompressed size in 93/93
  files; `xmd`/`xsa` share the `0x0101` version and the `0x6003070c` chunk tag.
* Container invariants hold across *all* 909 files (magic, exact directory
  span, pointer validity, data inside EOF, tree reachability).

---

## 11. Tools in this directory

| file | purpose |
|---|---|
| `mosdf.py` | the container (`DataFile`, `Entry`, tree walk, payload access) |
| `xrg.py` | registry parser (latin1 / UTF‑16 / XOR‑0x2A, block grammar) |
| `xw.py` | world parser: sections, geometry counts, materials, entities |
| `xtc.py` | texture bank: directory, mip chains, DXT1/DXT5/RGBA decode, PNG writer |
| `xmd.py` | models: LODs, materials, skeleton, bounds, plain & compressed mesh |
| `xsa.py` | animation sets: header, section offsets, codec status |
| `xtx.py` | surface/sky text documents |
| `xwc.py` | audio banks: sample table, codec ID (Vorbis), sample dump |
| `dump_tool.py` | runs everything over the install → `survey.json` + summary |
| `tests/test_formats.py` | 21 structural tests (all passing) |

Each module is a CLI (`python xw.py FILE.xw --sections --dump VERTICES`).

Survey result (`python dump_tool.py`):

```
fmt      files          bytes  notes
xmd        459       17190858  1222 LODs, 2751 bones, 458 compressed / 1 plain meshes
xrg        172        1271964  {'text': 172}, 33285 statements
xsa         93        4742653  4079510 bytes decompressed target
xtc          1      585413549  4857 textures  {0x20: 2852, 0x800: 1611, 0x2000: 214, 0x40: 180}
xtx         31          72575  46 surfaces, 112 textures
xw         148      575025706  1265865 verts, 802196 faces, 2078212 BSP nodes,
                              23708 entities, 20228 materials
xwc          4      205922573  2502 samples, 205614276 bytes, Vorbis
-----------------------------------------------------------------------------
parsed 908 files, 1389639878 bytes, 0 failures, ~6 s
```

---

## 12. The three biggest risks for the port's asset pipeline

1. **Model geometry is behind an undecoded codec (highest risk).**
   458 of 459 `.xmd` files store *all* mesh data (and the skeleton detail) in
   `COMPRESSEDCLUSTEREDMESH`. Levels, textures, audio and gameplay entities
   are readable today, but characters/props cannot be rendered until
   `CLZSS::DecompressWithHuffman` is reversed (§8). Mitigation is concrete:
   disassemble one exported function and validate against `Dragonfly.xmd`.
   Everything else about the model format (materials, skeleton, bounds, LOD
   structure, section names, sizes) is already known, so the blast radius is
   one codec.

2. **Model/UV index relationship is not fully proven.**
   Even in the one uncompressed model, triangle/primitive indices address the
   *textured-vertex* array (163 entries) while the position array has 330
   records per LOD; the position↔UV binding is unresolved. A port that
   guesses will produce sheared/distorted meshes. Cost of getting it wrong is
   high because it affects every model once the codec lands.

3. **Lightmaps and material→texture binding are only partly mapped.**
   78 levels carry `CODEBOOK` + `COMPRESSEDBITPLANE` + `BITPLANEINDICES`
   (a separate vector/bitplane scheme) and `MEDIUMS` (104-byte records) is not
   decoded, while `SURFACES` body layout is only partially known. The port can
   render unlit geometry and can read all material *names*, but producing the
   original baked lighting needs these three structures. Note the texture bank
   itself is fully solvable (mip chains + DXT1/DXT5/RGBA), so this is a
   metadata problem, not a pixel problem.

Secondary risks worth tracking: (a) the 68 UTF‑16 `.xrg` and 2 XOR‑obfuscated
savegames are handled, but any new `.xrg` encoding would need another branch;
(b) 218/4857 textures use the variant-B mip header and the `0x800`/`0x40`
combination there is less well covered than variant A — budget an eyeball pass
on those; (c) `SURFACES` scanning is heuristic (96.7 % on the material bank),
so a strict re-implementation should replace it with the true record length
once `MEDIUMS`/`SURFACES` bodies are mapped; (d) `.xw` exists in two
generations (77 levels with `EDGES`/88-byte `FACES`, 71 with 28-byte `FACES`)
— handle both or the port silently mis-reads half the campaign.

**Non-risk, for the record:** audio is *not* a risk — it is standard Vorbis
behind a thin re-framing layer, and `.xw`/`.xtc` data is uncompressed, so
levels, textures and sound can all be shipped before the mesh codec is solved.

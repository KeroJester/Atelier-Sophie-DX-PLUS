# Porting Escha & Logy DX field maps into Atelier Sophie DX — Working Notes

Status: Initial testing reached Fallen Ruins terrain. The current VFS build covers
`AREA_13_01..05` and has passed offline checks for model topology, prop placement,
collision archive entries, and field XML. The rebuilt overlays still need an
in-game pass.
Tooling: `tools/build_fallen_ruins.py` (does all conversion), `src/PlayableLogy.cpp` (field registration, hooks).
All output goes through the VFS overlay (`Mods/PlayableLogy/VFS/<PAK>/...`); no vanilla file is modified.

## 1. Where things live

| Thing | Escha & Logy DX (DX11) | Sophie DX (DX9) |
|---|---|---|
| Terrain/main archive | `Data/x64/Field/<MAP>/<MAP>.elixir.gz` | `PACK00_00` `\Data\Win32\Field\<MAP>\<MAP>.elixir.gz` |
| Props archive | `<MAP>_Obj.elixir.gz` | `<MAP>_Obj.elixir.gz` |
| Sky sphere | `Data/x64/Field/C_SPHERE/*.elixir.gz` | `PACK00_00` `...\Field\C_SPHERE\` |
| Field XML (camera/fog/light) | `Saves/field/<MAP>.xml` | `PACK01` `\Saves\field\<MAP>.xml` (+ `.xml.e` for vanilla maps) |
| Map registry | table in exe | 0x50-byte entries at `.rdata` RVA `0x94ab10` (mapName, skySphere, fov, spawn xyz...) |

Containers are `CRAE` archives, chunked zlib (`u32 compSize, zlib data`, ends with `u32 0`). Entry table at 0x1c, 56 bytes each (`u32 off, u32 size, char[48] name`). Count at +20. Same format in both games.

## 2. Conversion rules (all implemented in build_fallen_ruins.py)

1. **G1T textures** (`GT1G0600`): platform u32 at +20: `0x0a` (DX11) -> `0x00`. Per-texture format byte: `0x59 -> 0x06` (DXT1), `0x5b -> 0x08` (DXT5). Standalone field `.g1t`/`_pat.g1t`/prop `.g1t` use ext_flag `0x10` with a 12-byte extended header (`0c 00 00 00 00 00 00 00 00 00 00 00`) in Sophie; Escha has none. **Textures embedded inside the `.ktf` keep ext=0x02 and must stay the same byte size** (offsets in the KTF header are absolute).
2. **KTF terrain** (`KFTK0820`): header u32[2] platform `0x0a -> 0x00`; embedded G1Ts at header u32[4]/u32[5] converted in place; embedded `_MHK0100` heightmap (header u32[7]) platform `0x0a -> 0x00`.
3. **Main archive layout**: Sophie has 9 entries: `ktf, g1s, g1t, _pat.g1t, opl2, khm, _col.g1co, dummy, _colchara.g1co`. Escha has 7 (no dummy/colchara). We add `dummy` + duplicate `_col.g1co` as `_colchara.g1co`.
4. **`_Obj` archive slots**: Escha uses **5 entries per prop** (g1m, 4 dummies); Sophie uses **6**. Insert one extra `dummy` after every group of 5.
5. **`.opl2` (prop placement)** — this caused the first crash (null deref, RVA 0x17447f). Layout: `u32 count`, then per object: `u32 nameLen, name, int slots[N], u32 instCount`, then per instance `48 bytes (12 floats: pos xyz, rot xyz+pad, scale xyz+pad...), u32 tagLen, tag, 32 bytes tail`; file ends with `u32 0`. **N=5 in Escha, N=6 in Sophie**, and slot indices are into the `_Obj` slot array so they must be re-indexed `(s//5)*6 + s%5`, with a 6th slot of `-1` appended.
6. **G1M props/sky** (`_M1G7300`): The converter sets the `GM1G` platform to DX9 and rebuilds each submesh as a triangle strip (primitive 4). Degenerate indices bridge the source triangles and preserve winding. The converter updates submesh index offsets and counts, the index buffer section, and the enclosing chunk and model lengths. Offline comparison recovered all 197,285 original nondegenerate triangles in order across 176 models.
7. **Field XML**: The converter keeps Sophie's `pattern_map`, wind, and camera pitch defaults. Both Sophie camera variants use Escha's authored camera areas and points, with free camera disabled to exercise the original framing. Fog, light, sphere, HDR, and character shader settings come from Escha. The current conversion normalizes RGB vectors whose maximum exceeds 1 and still needs an in-game lighting comparison. The generated files declare UTF-8 and are parsed during the build.
8. **Sky selection**: The original registry uses `set-a15_01_sphere.elixir.gz` for areas 1, 2, and 5 and `set-black.elixir.gz` for areas 3 and 4. Both files are generated from the source install.

## 3. Registering a new field in the exe (runtime, in PlayableLogy.dll)

- The temporary world-map entrance uses Sophie's Fallen Palace entrance
  (`L06_FALLENPALACE_01`, slot 77). Sections 2–5 use placeholder slots 141–144.
- **The table is copied from `.rdata` into a live heap vector at startup** (`LoadField`, RVA `0x264f84`: `[*(0x1174050)+0x28]` = begin, `+0x30` = end, stride 0x50). Patching only `.rdata` after boot does nothing. `GetLiveFieldMapEntry()` patches the live copy.
- Format string for loading: `Field/%s/%s.elixir.gz` (`.rdata` `0x96b510`), `_Obj` variant at `0x96b528`.
- The world-map entrance uses Escha's default spawn (55, 8, 69). A return
  through the section 2 door uses the original door's arrival position.
- Internal doors use native field gimmick rows (types 29 and 19) installed in the
  live field information table (`manager + 0x40`, stride `0x48`, gimmick-list
  pointer at `+0x28`). The stage builder generates
  `src/FallenRuinsTransitions.h` from the original trigger and prompt volumes,
  destination spawns, and facing angles.
- Other relevant vtables: `FMStateTalk` `0xa9c688`, `FMStateGimmickWarp` `0xa9ca78`.

## 4. Debug workflow that worked

- Select Fallen Palace from Sophie's world map to enter AREA_13_01. Use the
  doors to travel onward and back. The world-map label is unchanged.
- `Mods/PlayableLogy_crash.log` gives RVA + stack RVAs for any crash; `Mods/PlayableLogy.log` shows VFS mounts and hook output.
- The field-settings loader now feeds the imported XML to Sophie's native parser
  at the verified load/parse block (RVA `0x186839`). A
  `[FallenRuins] Field XML AREA_13_01.xml: parser result 0` entry confirms that
  the game read the authored camera settings. The view still needs a live
  comparison with Escha & Logy's vanilla camera.
- Scratch inspection scripts are in `brain/<conv>/scratch/` (`parse_opl2_exact.py` was the key one).
- Run `python Mods/PlayableLogy/tools/build_fallen_ruins.py` from the Sophie DX install to regenerate the VFS overlays. The converter expects the Escha and Logy DX install beside Sophie DX.

## 5. TODO

- Confirm prop and sky geometry in-game with the rebuilt triangle strips.
- Verify sky sphere + lighting look; add `\Saves\FieldMap\sky\<MAP>.xml` if the default sky weather is wrong.
- Collision check (walk, no fall-through), `_colchara.g1co` is currently a copy of `_col.g1co`.
- All five Escha field rows select BGM 209 (`fm_last01`). The imported slots share the entrance's native region ID and use Sophie's palace cue 35 in the BGM fields (`+0x04`, `+0x08`). The field ambience dispatcher reads `+0x10` and `+0x18` as sound cues, so those fields retain their native values. The native transition code skips playback changes when the queued cue is already playing. Inside the imported area, the palace cue resolves to Sophie DX's bundled `Data/Win32/Sound/BGM/pack01/a15_fm_last01.kvs`. Its decoded audio and loop header match the source file. The redirect clears on world-map entry or a field change outside the imported slots. Continuity still needs a live check.
- Add the eventual entrance portal and return transition. The final portal location is open.
- The imported doors request no activation cue. Native effect and ambience
  cues are also muted for the lifetime of a field-change state between two
  imported sections. The shared field BGM still plays.
- Identify how Escha places gathering points and map the recovered source item IDs to Sophie items. The recovered gathering rows define material pools and weights.

## 6. Original gameplay data

The main stage builder writes `fallen_ruins_gameplay.json` with the original
default spawns, BGM, transition records, and gathering pools from the local
Escha & Logy DX executable. The standalone extractor prints the same data.
All eight internal links have reciprocal records. Each area supplies four
gathering entries with weights totaling 100.

| Sections | Trigger XYZ | Destination XYZ | Facing |
|---|---|---|---|
| 01 → 02 | (76.8, 3.2, 82.0) | (66.2, -1.2, 83.5) | 180° |
| 02 → 01 | (64.0, -0.1, 87.7) | (74.3, 4.4, 85.7) | -35° |
| 02 → 03 | (107.5, -5.6, 100.6) | (101.5, 8.0, 120.3) | 90° |
| 03 → 02 | (98.2, 8.0, 120.4) | (104.3, -6.2, 103.8) | -45° |
| 03 → 04 | (122.5, 19.6, 129.0) | (99.7, 20.0, 131.6) | -180° |
| 04 → 03 | (100.0, 20.0, 135.5) | (122.4, 16.8, 119.3) | 180° |
| 04 → 05 | (129.9, 40.5, 119.4) | (118.0, 23.0, 99.0) | 90° |
| 05 → 04 | (115.0, 23.0, 99.3) | (127.4, 40.5, 117.0) | -135° |

## Flameu encounter and Dusk enemy importer

DX Plus places Flameu in `AREA_13_05`. Interacting with her starts the battle.
After victory, hide her. The first runtime milestone is loading the actual
Flameu battle from that interaction. Full parity includes the original
mechanics, animations, effects, and attack cameras.

### Offline staging

Run from the Sophie DX installation with the Escha & Logy DX installation
beside it. Choose a new scratch output directory.

```sh
python Mods/PlayableLogy/tools/stage_dusk_enemy.py \
  --output /tmp/dxplus-flameu-registration \
  --battle-profile flameu \
  --skill-prefix SKILL_COMMON_MOB24 \
  MOB24A PC37 E3D_MOB24A_01_SHIELD E3D_MOB24A_02_NEEDLE E3D_MOB24A_03_BEE
```

`PC37` is the field character. Five source character rows use the battle
model `MOB24A`. The other three tags are the shield, needle, and bee objects.
The tool stages 24 archives and records source XML rows and opcode operand
counts for 15 EBDs. Three are common MOB24 scripts and 12 are the
`TRUEBOSS_00` scripts referenced by the source move tables.
Source script filenames are matched case-insensitively.
The same tool staged Gullveig (`MOB23A`), yielding two archives and four
prefix-matched scripts.

The manifest lists each model's named shaders against both games' shader
registries and records the G1H signature for each cloth dependency.
`--sophie` can point at a separate Sophie install for this comparison.
The optional Flameu profile reads five formations at slots 116–120 and
follows their single monster entries to IDs 64–68. Those records contain
2, 2, 2, 3, and 4 stat variants. Each variant contributes its primary
monster skill IDs, EBD references, source AI rules, and action-slot map. The
manifest includes the source skill names and numeric combat records. The earlier `LASTBOSS_10` and
`LASTBOSS_11` groups are Gullveig and Regalveig. The importer also
reports Sophie's first native final-boss formation as a layout reference.

The profile writes a 92-byte Sophie test formation for source group 120,
using target test group 41 and reserve monster 176. The manifest includes
the original target words for runtime comparison. The profile also stages
the level 99 formation’s opening level, HP, attack, defense, and speed
(99, 99999, 562, 383, 490). The three later source rows are retained in the
manifest for phase integration. Sophie's
four monster tables share the target stat record exclusively for reserve
slot 176. The loader checks both destination rows before applying the
test stats and encounter formation, and restores the stats if the
formation write fails. A host-side harness exercised the disabled,
mismatch, rollback, and successful cases. The profile also writes
five draft Sophie XML tables. Character slots 191 and 192 bind the field
`PC37` and battle `MOB24A` assets through unreferenced dummy bases
`MOB04A` and `MOB04B`. The draft uses Sophie's `CharaTag` field for
attachment rows and 30 Hz frame ranges for motion divisions. Offline
checks confirmed both model paths, all battle frame ranges, and the
original XML rows outside the selected slots.

The loader can mount a staged package from `Mods/PlayableLogy/FlameuStage`
with `MountFlameuStage=1`. It loads the character and object archives into
`PACK00_01` and applies Logy's existing patches on top of the staged
character tables in `PACK01`. Explicit VFS files take precedence. The
switch defaults to 0 in code. A host-side harness exercised the PAK builder
against the local archives, including complete and missing packages,
combined Flameu and Logy XML, and case-insensitive VFS precedence.

The importer extracts Flameu's field placement from
`EVENT_MM12_ST3_031.ebd`. The event selects field 97 and adds actor 17
at (121.33, 23.88, 99.07), facing 261°. This is the authored pose for
the interaction actor. Sophie also recognizes the 14-operand
`ECT_FIELDMAP_CHARA_ADDITION_EX` command (`0x71000004`), and its
`setForceEncount` binding enters the native forced-encounter state.

The experimental `FlameuBattleProbe` build dispatches the actor-add command
on the normal field update in `AREA_13_05`. It waits for the native actor
lookup, then shows the native Talk prompt within four horizontal field
units. The regular field interaction button requests group 41 through the
same queue used by `setForceEncount`. The probe logs both actor positions
and entry into Talk range.
The build records each step in
`Mods/PlayableLogy.log`. The installed probe package includes a copy of the
previous DLL and INI. Both probe flags can be set to 0 to disable the test.
A Steam run confirmed the Talk trigger and loaded the battle with MOB24A.
Flameu's turn crashed in the native battle-event loader at RVA `0x17447f`
when it dereferenced a null event object. The trace build records skill script
paths passed to that loader, field settings requests, and BGM file opens.

Sophie’s numbered normal-attack lookups (`30`–`33`) resolve to the single
mounted Sterilize script. The compatibility move bank maps Sophie’s boss
skill records 368, 371, and 369 to level 99 source records 361, 438, and
365. Both AI contexts can select all three actions. The source formation's
four rows also define phase transitions, other attacks, and four passive
records. Those remain pending along with source damage tuning and projectile
effects.

The source Core field record specifies battle preset 25 at offset `0x14`.
The importer stages the converted `BF_POINT25` geometry, prop, and collision
archives under `sophie_battle_arena/BF_POINT25`. Sophie battle preset 25 maps
to field slot 125 through the battle arena table at RVA `0xeda8c0`. The probe
mounts both archives in PACK00_00 and selects preset 25 in the Core's live
field record at offset `0x24` before dispatching the encounter. Arena load,
lighting, and default battle camera still need a Steam check. E&L's EN
battle arena table at RVA `0xd6ecc0` has 0xA0-byte records. BF_POINT25's
terrain translation is (-32, 0, -32), scaled by 100 by the source constructor.
The importer now reads the translation directly from that row. Sophie reads
the staged settings through a hook at the dedicated battle XML parser after
the prior run mounted the XML without reading it. The enemy-target camera
override uses the source's actor-relative targeting pattern with a raised,
wider eye position. This framing still needs an in-game check.

The first Steam run reached the normal update in `AREA_13_05`. The crash
followed actor addition at render-submission RVA `0x5ff156`, before any
encounter request. The next probe uses `--probe-render`, which substitutes
the five unresolved shader names with native Sophie shaders as a diagnostic.
The 12 changed bindings are confined to the PC37 and MOB24A model archives.
Geometry, animations, cloth payloads, and encounter records were verified
unchanged. The DLL now logs when the engine reads PC37 and MOB24A archives.
The subsequent Steam log confirmed the PC37 archives loaded and the
actor survived field entry. Sophie registered PC37 in its NPC list.
The interaction build uses the NPC for proximity and passes the
absent-enemy ID to the forced-encounter state when the NPC has no matching
entry in the field enemy list.

An isolated baseline Wine launch failed before Sophie started.
`wineserver` could not bind its local socket in the workspace sandbox.
Runtime testing requires a session that can launch Sophie.

The shared converter now handles empty and multi-buffer G1MG chunks.
Offline comparison recovered all 45,196 nondegenerate source triangles in
original submesh order and winding across 18 models. Animation payloads
match the source bytes. The five map builds and both sky archives match
the current overlays byte for byte.

The staged models now use Sophie's `_M1G6300` envelope. The converter keeps
the shared 192-byte FM1G payload and checks that all removed bytes are zero
before changing `FM1G0300` to `FM1G3200`. An empty E&L RTXE is replaced by
the default `RTXE0100` record found in PC09A and 54 model parts from 15
native Sophie enemy archives. This was verified across all 18 staged
Flameu G1Ms. Geometry, skeletons, textures, animation and cloth match the
previous staging build byte for byte.

### Attack animation sequencing

To stage an encounter from a single command, use its Escha & Logy group
ID. The importer stages primary battle models and script-spawned actors,
allocates scratch Sophie character slots, and produces script previews
with matching actor registrations and known sound mappings. It also stages
the referenced Japanese and English voice clips in shared free Sophie
voice slots and rewrites their cue IDs. The manifest
records verified common effect IDs and unresolved commands with their
original operands and locations. Previews retain unresolved commands for
offline inspection. Its manifest lists the native bindings
still required. The battle record plan includes each phase's base stats
and the Sophie formation extensions seen in matching native records.
It fills the extension only when the matching records agree, and leaves
new enemy and encounter IDs pending. Group 120
also runs the existing Flameu stage builder for regression checks. The
output goes to a new scratch directory.

```sh
python Mods/PlayableLogy/tools/import_dusk_enemy.py 120 --output flameu-import
python Mods/PlayableLogy/tools/audit_flameu_anims.py --stage flameu-import/sophie_stage
```

The `sophie_combat_records` manifest entry keeps each source move in its
original slot, with its name, combat parameters, and script reference.
For each source variant with AI, the importer also emits a native-layout
AI bank with relocation entries for Sophie's two rule-list pointers.
It flags source selectors and conditional rules that still need runtime
validation. The bank files are offline artifacts, and target skill IDs
remain unassigned.

The import automatically assembles `kit.json`. It lists each variant's
scripted moves and passives under their original names, AI bank
relocations, and checksummed asset files. The importer checks the kit
before it reports a successful offline build.

Use `validate_dusk_import.py BUILD --sophie .` to check script tracks,
move slots, AI bytes and relocations, and the expected original records
for the existing Flameu probe. The optional `--require-ready` switch exits
with status 2 if any activation blockers remain. Ordinary offline checks
exit with status 1 if the bundle is invalid.

The additive registration plan assigns scratch encounter, monster, and
skill IDs above the vanilla table ranges and rewrites formation members
and move slots against that mapping. Use `link_dusk_imports.py BUILD1 BUILD2
--output linked.json` to rebase those references across several builds.
Add `--asset-output linked-assets` to allocate one set of actor and
voice IDs, deduplicate identical model archives, and regenerate each
encounter's scripts against those shared IDs. These outputs remain
offline until Sophie's native lookups can load the added combat records.

Shared sound mappings require two reference scripts that agree on the
target ID and match the other cue operands. The manifest retains
conflicting observations. Flameu's native intro and defeat mappings
apply to her own encounter and are kept out of unrelated imports unless
the shared evidence independently supports them.

The presentation manifest records operand counts observed in Sophie's
native enemy and common events. Matched scripts use Sophie opcode
`0x7300002f` for source tracer commands with opcode `0x73000062`. The
importer preserves all 19 authored operands and appends two zero operands
only for effect IDs whose matching native commands use that form. Effect
IDs without an exact reference remain unresolved.

For a source encounter other than Flameu, the encounter inspector discovers
its member counts, skills, stat variants, AI rows, and script dependencies
from the Steam Escha & Logy DX English tables. It lists same-tag Sophie
actor candidates for verification.

```sh
python Mods/PlayableLogy/tools/inspect_dusk_encounter.py 60 --output cemetery.json
```

For attack-only iteration, run these commands from the Sophie DX install.
Choose a new output directory. The importer and full stage builder share
the same conversion code. Both tools accept `--source` and `--sophie`
for explicit install paths on Windows or Linux.

```sh
python Mods/PlayableLogy/tools/import_flameu_attacks.py --output flameu-attack-build
python Mods/PlayableLogy/tools/audit_flameu_anims.py --stage flameu-attack-build
```

The output contains all 12 encounter EBDs and a manifest with the original
names, 14 scripted skill records, four passive records, all four source
phase rows, and unresolved bindings. The nine previews remain outside
the live move bank. The importer prints
the ten most frequent missing mappings. The manifest's
`unresolved_cue_dependencies` list covers all 12 source scripts and
includes each affected skill name. It counts shared scripts once.
The audit exits nonzero while parity gaps remain.


The importer builds the intro from Sophie's native
`SKILL_COMMON_MOB24_APPEAR_00.ebd`. Its ten camera tracks match Escha &
Logy's source exactly and retain their authored order and parameters.
The script restores PC37 in the flying actor slot, keeps the three
supporting effect actors, and binds the rails and `B_APPEAR` divisions
0–9 to the boss actor in Sophie's battle-start event. The event loader
resolves monster 176 in the live battle and binds it to target alias
`10001` before dispatching the intro. The flight and the camera both
use this alias. It preserves the
actor waits, attachments, tint and fade commands, cleanup, and particle
and sound cues. All 19 referenced effect IDs are in Sophie's effect
registry. The sound cues use the IDs from Sophie's native script.

The source cocoon starts with a secondary diffuse texture blend of
100% (`0x72000021 [100]`). Just before the Bloom tracks, Escha & Logy
animates `texture2Ratio` from 1.0 to 0.0 over two seconds
(`0x72000022 [0, 200, 0]`). The source material
`CharaMTSt2O` exposes `Diffuse Texture2` and `texture2Ratio`.
Sophie's native copy of the intro retains both commands, but its battle
event dispatcher has no handlers for them. The current
`CharaMTSO` substitute also lacks the blend parameter. Faithful playback
requires both the two-texture material in Sophie and a handler for the
authored blend cues.
The importer records the six diffuse and grayscale texture pairs in
`MOB24A_MODEL.g1t` by following the original shader's submesh and material
bindings. Both textures in each pair are present in the staged archive
with their original mip payloads.

Both the source and Sophie character shader containers carry Shader Model
5 DXBC programs, even though the staged geometry and texture containers
use Sophie's DX9 layouts. The `--probe-cocoon-shader` scratch build keeps
the original `CharaMTSt2O` programs and material bindings, with a registry
overlay that assigns the shader to Sophie's reserved slot 23. The loader
now dispatches the two original commands to Sophie's named material
float setter. The ramp advances on the battle event's time scale. The
Steam test fired both cues but showed no grayscale transition and made
the cocoon look cloudy in combat. The live stage was restored to
`CharaMTSO`. DXBC reflection shows that the source shader adds
`sDiffuse2` at texture slot 2 and expects `sOutline` at slot 9. Sophie's
native material expects `sOutline` at slot 8. A shared G1S container
format alone is insufficient to establish the resource bindings.

Use the source script as the reference for actor registration, motion
divisions, waits, hits, cleanup, and camera tracks. Translate engine-specific
IDs at their call sites and validate the resulting track order against the
source before mounting.

Use the display name from the Escha & Logy skill record for each imported
action. Flameu's move table pairs each mounted script and its Sophie skill ID
with the source English name. The mounted actions are Sterilize
(`TRUEBOSS_00_0`), Genesis Thorns (`TRUEBOSS_00_3`), and Falling Needles
(`TRUEBOSS_00_4`).

- Sterilize creates two shield actors through Sophie character 189, mapped
  from E&L character 789. Its projectile delivers the original hit.
- Falling Needles creates eight needle actors through Sophie character 190,
  mapped from E&L character 790. It creates eight auxiliary actors through
  Sophie's common effect dummy 593. Its camera, projectile waits, damage cues,
  and cleanup match the source. The original cleanup calls
  `ECT_CHARA_SET_PROGRAM_MOTION_WAIT` after restoring alpha, scale, and
  position. The imported `ATTACK01` Div3 retains its 90–120 frame loop.
- Genesis Thorns now keeps all 46 source tracks, including eight needle
  actors and eight auxiliary effect actors. All three mounted attacks keep
  their source track order, camera commands, waits, hits, and cleanup. The
  staged Flameu, shield, needle, and bee motion archives retain the source
  G1A payloads byte for byte.
- The importer keeps effect-spawn cues that reference a registered Sophie
  G1E definition identical to the source definition. The manifest records
  each unresolved VFX or SFX cue with its original track, command index,
  and operands. The importer also maps sound IDs by pairing corresponding
  cues from both games' Flameu intro. Every paired cue has identical actor,
  timing, and other playback operands. This restores 31 attack sound cues.
  The attack audit still reports 126 unresolved VFX cues and five unresolved
  sound cues across the three attacks. The unsupported tracer/spawn commands
  and G1E definitions that differ between games still need translation.
  Playback, actor cleanup, and return to idle still need a live check.
- Formation 120 has 40 phase-to-script references across 12 source scripts.
  The manifest groups shared scripts once and retains the individual skill
  records, including Bee's Charge and Guardian Bee's Fury on script 2 and
  Spring Storm and Four Seasons on script 5. The bee model and its BEE00
  attachments are registered in the staged Sophie character tables. The
  remaining attacks and source phase rules are pending runtime integration.

Five additional attacks are staged in `sophie_attack_previews`. Bee's
Charge, Spring Storm, Flash Frost, Soul Absorb, and Winter Begins preserve
41 camera tracks byte for byte, and the preview voice banks contain the
11 additional source clips in each language. Bee's Charge shares its
script with Guardian Bee's Fury, and Spring Storm shares its script with
Four Seasons. Those skill records retain distinct combat data. The five
previews still need effect translation, native combat bindings, and live
validation before they can join the encounter.

### Additive runtime registration

Historical. This section records the startup-trace preflight. The
full-text planner and the activation loader described in "Reference:
engine and format findings" below supersede it.

The startup diagnostic in `Mods/PlayableLogy_battle_tables.csv` captured
371 candidate references across 79 functions on the installed build.
Exact table-base references reach 20 skill functions, 52 monster
functions, and four formation functions. Existing local dumps provide
14 skill-ID bounds-check candidates. The scan is disabled after capture.
The trace contains candidates from RIP-relative byte patterns, so confirm
instruction boundaries and caller behavior before patching.

```sh
python Mods/PlayableLogy/tools/read_dusk_battle_trace.py \
  Mods/PlayableLogy_battle_tables.csv --dumps Mods/BattleTableFunctions --objdump objdump \
  --linked linked.json --sophie . --output runtime-plan.json
```

The dry run checked 370 direct table-base LEA candidates against 11
synthetic table allocations using the linked Flameu, Regalveig, and mixed
encounters. The follow-up capture saved 78 functions to
`Mods/BattleTableFunctions/`. Disassembly confirmed 370 of 371
references and 29 bounds checks (one encounter, 14 monster, and 14 skill).
Temporary copies of all 78 functions passed a second disassembly after
relocation. Their address operands resolve to the intended tables, and
their bounds branches retain their original instructions. The simulation
records hashes for all 11 contiguous vanilla table prefixes.

The scan is disabled again. `build_dusk_runtime_preflight.py` encodes
the verified dry run for the loader. With `BattleTablePreflight = 1`,
a diagnostic DLL can read `Mods/BattleTablePreflight.bin`, verify live
reference and bounds-branch bytes, copy all vanilla prefixes to reachable
scratch memory, and release the copies. A captured-image fixture passed
and rejected modified reference bytes, a modified branch, and a truncated
plan. Preflight format 2 also writes verified formation rows above the
vanilla prefix. The combined test populates Flameu and the mixed
encounter, and reports Regalveig as pending because the matched native
formations disagree on the extension. The runtime still needs imported
monster, skill, and localized name records, pointer relocations, and a
way to publish the expanded tables together. The installed DLL
still runs the existing visual probe.

### Handoff and reproduction

Start with [Flameu-Port.md](../../Flameu-Port.md) for acceptance criteria
and the status board. The goal is one generic, additive importer: any
E&L DX encounter becomes new Sophie encounter, monster, and skill IDs
without replacing a vanilla record. Flameu (E&L formation 120) is the
regression case. Fix problems generically: verify the cause first, then
add a check to the package audit or the validator so the same class of
problem fails the build for every import.

#### Current state (2026-12-01)

Flameu runs in game as appended encounter 451, monster 177, and skills
725 to 742, on Proton, through the DuskStage test package.

- Verified live: the additive tables activate at the title screen. Talk
  to the Blue Puni in the atelier and encounter 451 starts. Flameu spawns
  with her model, takes turns, uses her imported attacks with their
  animations and effects, and hits hard with the calibrated damage.
- Fixed after live crashes: the per-monster voice table (crash on her
  first turn) and the name-derived normal-attack scripts (crash at
  `Skill_MONSTER_DUSK_BOSS_TRUEBOSS_04_31.ebd`).
- Installed but not yet seen live: slots 30 to 33 now play Sterilize,
  runtime scripts drop the 159 unresolved cues, and the import's own
  voice bank is mounted. The previous build gave her Luard's normal
  attack, and the player saw Sterilize looking wrong.
- Not yet tested: victory, loot, return to the field, save and reload,
  and phase transitions at 65, 45, and 30% HP.
- Known gaps: no intro (needs the PC37 actor), E&L SPD drives frequent
  Sophie extra actions, no drops, English names only, not in the monster
  encyclopedia, and 159 cues dropped pending mappings.

#### What is installed

- `Mods/PlayableLogy.dll` is the DuskStage build (`src/PlayableLogy.cpp`,
  `src/BattleTableActivation.h`, `src/MonsterImage.h`).
- `Mods/PlayableLogy.ini` sets `DuskStage = 1`, `DuskActivate = 1`,
  `DuskFieldChara = 16` (Blue Puni), and `DuskEncounter = 451`. It keeps
  `MountFlameuStage = 1`, `FlameuBattleProbe = 1`, and
  `FlameuTestInAtelier = 1`, because the Talk trigger and the BF_POINT25
  arena still come from the probe code. With `DuskStage = 1` the loader
  mounts DuskStage instead of FlameuStage's tables and scripts, skips the
  reserve-slot registration, the move-bank detour, and the probe intro,
  and serves DuskStage's voice bank.
- `Mods/PlayableLogy/DuskStage/` holds the package (layout below).
- `Mods/.dusk-test-backup/` holds the DLL and INI from before the
  additive tests. To restore, copy both back and delete DuskStage. The
  player backs up saves and does not save after test battles.
- Local diagnostics that must stay out of any release: the decrypted
  `.text` dump (`SophieText.bin`, kept in the session scratchpad, never in
  the install), `Mods/PlayableLogy_battle_tables.csv`, and
  `Mods/BattleTableFunctions/`.
- `Mods/PlayableLogy/FlameuStage/` is the hand-built probe. It still
  supplies the arena, the Talk trigger's field-spawn command, and the
  shader-substituted model archives that the package overlays.

#### Rebuild the DuskStage package

Run from the Sophie install with Python 3.11 or newer, GNU `objdump`,
and the MinGW x64 compiler. The tools default to the sibling Steam E&L DX
install (`--source` and `--sophie` override). `SophieText.bin` comes from
one title-screen launch with `DumpDecryptedText = 1`. Move it out of
`Mods/` afterwards.

```sh
out=$(mktemp -d); T=Mods/PlayableLogy/tools
python $T/import_dusk_enemy.py 120 --output "$out/flameu"
python $T/validate_dusk_import.py "$out/flameu" --sophie .
python $T/link_dusk_imports.py "$out/flameu" --output "$out/linked.json" \
  --monster-image "$out/monsters.bin" --skill-image "$out/skills.bin"
python $T/plan_dusk_table_relocation.py SophieText.bin "$out/linked.json" --sophie . \
  --output "$out/table-plan.json"
python $T/build_dusk_activation_plan.py "$out/table-plan.json" "$out/linked.json" \
  --output "$out/BattleTablePlan.bin"
python $T/build_dusk_runtime_package.py "$out/linked.json" --plan "$out/BattleTablePlan.bin" \
  --monsters "$out/monsters.bin" --skills "$out/skills.bin" \
  --probe-stage Mods/PlayableLogy/FlameuStage --sophie . --output "$out/DuskStage"
x86_64-w64-mingw32-g++ -shared -O2 -Wall -Wextra -std=c++17 -static -static-libgcc \
  -static-libstdc++ Mods/PlayableLogy/src/PlayableLogy.cpp -o "$out/PlayableLogy.dll"
```

Expected results:

- The validator passes. `--require-ready` exits 2 with the remaining
  blockers.
- The linker reports 1 monster with 41 relocations, and 18 skills with
  272 relocations.
- The relocation planner reports 376 table references (2 end pointers),
  41 bounds patched, and 8 kept.
- The package builder reports 159 unresolved cues dropped, 5 registered
  actor rows audited, and an empty audit problem list. Any audit problem
  fails the build.

Package layout:

```text
BattleTablePlan.bin  BattleMonsterImage.bin  BattleSkillImage.bin
PACK01/Event/skill/Dusk_<script>.ebd         runtime attack scripts
PACK01/Event/skill/Skill_<monster>_30..33.ebd normal-attack presentations
PACK01/Saves/chara/*.xml                     character tables
PACK00_01/Data/Win32/...                     converted archives + probe overlays
sophie_voice/{Voice,EnglishVoice}/Series15000.fp(l)
package.json                                 hashes, overlays, dropped cues, audit
```

Install by copying DuskStage to `Mods/PlayableLogy/DuskStage` and the DLL
to `Mods/`. Keep `Mods/.dusk-test-backup` until the test series ends.

Host fixture tests for the loader live in the session scratchpad
(`hosttest/activate.cpp` with a Linux `windows.h` shim). They load the
captured process image with the decrypted `.text` spliced in. They check
verify-only mode, activation (every reference, bound, appended row, voice
entry, and the model stub), rollback, and second-activation refusal, also
under ASan and UBSan. Rebuild the fixture image if the scratchpad is
cleared.

The multi-import checkpoint (Flameu, the mixed encounter 60, and
Regalveig 115) still builds and validates offline. Pass all three builds
to `link_dusk_imports.py` with `--asset-output`. The package builder
supports one import until linked asset namespaces are mounted.

#### Where to resume

1. Read the next live result. It should show Sterilize on her normal
   attack, the effect of the dropped cues, her voice, and victory and
   return to the field if the player wins. Read `Mods/PlayableLogy.log`
   (battle event lines) and `Mods/PlayableLogy_crash.log`. Check the
   crash log's timestamp against the run.
2. Intro: have the importer stage every actor the intro uses (Flameu
   needs the flying PC37 model). Add the intro script to the package
   audit, and bind the boss through the battle target slot as the probe
   does (`battle + 0x2850`), keyed by appended monster ID instead of 176.
3. SPD calibration: Sophie rolls extra actions from `(SPD - 50)^c`
   (0x140403bf0). E&L SPD sets turn frequency on its timeline. Derive a
   mapping in the same way as the ATK calibration, and ask the player
   whether to match E&L pacing or keep her aggressive.
4. Map the 159 dropped cues (87 effects, 47 sounds, 20 tracers, 5
   motions). Each one is listed in `package.json` with its script, track,
   and source ID. `source_effect_dependencies` in the manifest lists the
   source G1E files.
5. Per-encounter reference DEF for weaker encounters (the mixed
   encounter is up to 90% off at 300). The remaining blockers in the
   mixed and Regalveig imports are ACT_MOVE_COMPUSLION, two uncompared
   damage ACTs, and E&L earth.
6. Distribution: the relocation plan needs a decrypted dump. Either ship
   a preparation step that captures it once, or move the scan into the
   loader, which can read `.text` after decryption.
7. Multi-import packages: mount linked asset namespaces, so actor rows,
   voices, and phase-row actor IDs come from `presentation.json`.
8. Drops (item ID mapping), localized names, monster encyclopedia
   entries (the 177-entry arrays are left alone today), Time Card
   behavior, and the remaining Runtime gaps below.

#### Reference: engine and format findings

Additive tables and relocation

- Native counts: 451 formations, 177 monsters, 725 skills. Appended IDs
  start right after them.
- The startup trace (`read_dusk_battle_trace.py`) missed 5 references
  and 12 bounds checks. The full-text planner `plan_dusk_table_relocation.py`
  supersedes it. It finds every LEA that addresses a table base or its
  exact end (loop-end pointers). It patches compares against a table's
  size or size - 1 when the function (bounded by int3 padding) also
  addresses that family, plus bare `cmp; setcc; ret` validity tests. The
  8 compares it keeps guard fixed 177-entry per-monster arrays (save
  data, library lists, `0x14118f42c`), so appended monsters take their
  existing out-of-range paths there. `.pdata` misattributes leaf
  functions, which is why the planner uses int3 bounds.
- The twelve relocated tables are formation (0x5c), formation names,
  monster JP/EN/SC/TC (0x38), monster names, skill JP/EN/SC/TC (0x70),
  and the per-monster voice table at 0x140ed92f0. The voice table is
  indexed with no bounds check by 0x140410f10; that was the first live
  crash. Appended monsters get an all-null voice block. Scans for other
  code-referenced arrays of exactly 177, 451, or 725 entries, and for
  functions called with an actor's monster ID, found only name tables
  and two read-only arrays (0x14118f42c counts, 0x14119c8c8 with about
  130 entries).
- `BattleTableActivation.h` (plan format DBTA v1 from
  `build_dusk_activation_plan.py`) verifies every planned instruction and
  bound, both record images, the model call site, and RIP-relative reach.
  It builds the tables in scratch memory with vanilla prefixes copied
  byte for byte and a zeroed terminator entry. Only with
  `DuskActivate = 1` does it patch, and any failure restores every
  changed byte.
- Monster models: BtlCharaMonster's constructor (vtable 0x140a4fa80)
  calls BtlChara::Init with `monster ID + 16`. That is a Chara.xml row;
  row 0 is Sophie, and the CHARA name table is offset by one. The loader
  redirects only appended IDs at 0x14034cc7c to each import's
  primary-actor row. No other code converts monster IDs to Chara rows.
- The formation picker 0x1401607f0 loops `cmp edi, 0x1c3` (count form).
  The planner patches it, so forced encounters find appended groups.

Monster records (`plan_dusk_monster_records.py`, DMON image)

- Sophie's 0x38 row holds name, six header ints, the monster-level script
  pointer, drops, and stats. E&L's 0x30 row has the same header layout
  and family enumeration (family 8 is the story bosses) without the
  script pointer. Stat variants are 0x80 bytes and end at level -1;
  reserve row 176 is the one exception. +0x60 holds the AI bank, +0x68
  the move bank, +0x70 the strength passives (499 to 501), and +0x78 the
  phase rows. The monster-level script path is emitted as an empty
  string, as on the tested reserve monster 176.
- Stat words 0, 1, 3, 4 (level, HP, DEF, SPD) come from the source. ATK
  and dmgMin/dmgMax (words 5 and 6) come from the damage calibration.
  Words 7 to 9 are break HP, break recovery, and break auto-heal (they
  mirror `PartyInitInfo`). The remaining words come from an
  encounter-used native template of the same family and size, nearest in
  level (Flameu and Regalveig use Shadow of Oblivion).
- Phase rows (E&L variant +0x48, Sophie +0x78) are 5-int rows ending
  in -1. Condition 9 tests one character's HP percentage: the parameter
  is that character's Chara row (Sophie's Demon King checks
  CHARA_DEMONLORD_01, Flameu checks her actor 86). Rows are emitted with
  the actor remapped through the import's bindings and rebased by the
  linker in a shared asset namespace. Row kinds (1 to 9) are assumed to
  be a shared enum; this is unverified until phases are seen live.
- Still open per monster: E&L stat field 5 and the four resistances,
  drops, and JP/SC/TC names.

Skill records (`plan_dusk_skill_records.py`, DSKL image)

- Both games use two 6-int effect slots (effect, attribute, min, max, a,
  b). Effect IDs are indices into each game's `ACT_*` name table (E&L
  0xcf5240, 234 names; Sophie 0xd861e0, 320 battle effects followed by
  `ACT_MIX_*`), and effects map by name. Gust's ports of E&L machine
  skills (Sophie rows 75 to 131, h5 = -1) agree on 158 slots and
  substitute 13. They also supply the tier map (0 to 0, 2 to 3, 5 to 3).
- Attributes map E&L -1 (ELEMENT_PHYSICS) to ATT_A_PHY, 0 to FIRE, 1
  (water) to ICE, and 2 (wind and lightning) to THUN. E&L 3 (earth) has
  no Sophie attribute.
- Sophie's battle switch ignores 152 ACTs. Passives are evaluated
  elsewhere. An active E&L power-damage ACT that Sophie ignores becomes
  ACT_DAMAGE_HP (Four Seasons' ACT_DAMAGE_4ELEMENT). Other ignored active
  ACTs block. `sophie_battle_acts.json` holds the generated classification
  (names only).
- h3 is break damage: 0.563 × the power midpoint, the median over 108
  encounter-used Sophie enemy skills. Non-damage skills use 0.
- Skill rows carry explicit `skill/Dusk_*.ebd` script paths. Bee's Charge
  and Guardian Bee's Fury stay distinct records that share one script.

Damage (`dusk_damage_model.py`)

- E&L: `max(P*ATK/100*(100+Lv^1.65/50)/100 - DEF/4, base/5)`, with
  ATK = stat 5 and DEF = stat 6. Elemental hits skip DEF. Sophie:
  `dmgMin/dmgMax*P/100`, shifted by `(ATK-DEF)/5` and `±|ATK-DEF|^0.8`,
  with ATK = stat 8 and DEF = stat 9. Sophie never reads the attribute on
  the damage path, so DEF always applies.
- Calibration (chosen by the player): dmgMin = dmgMax =
  `ATK*(Lv^1.65/50+100)/100`. Sophie ATK is solved so the shift equals
  -DEF/4 at the reference DEF (`--reference-def`, default 300, which gives
  ATK 99). Elemental skills gain `100*(refDEF/4)/dmgBase` power. Flameu
  stays within 3.4% of E&L at power 100 for DEF 100 to 600.
  ACT_DAMAGE_PERCENT and ACT_DAMAGE_TURN compute the same values in both
  games. The 1.2x ATK branch for some attackers is unexplained.

Scripts, presentations, and audits (`build_dusk_runtime_package.py`)

- The move loader 0x14041d450 resolves move slots 0 to 13 through the
  move bank to skill script paths (0x1402caf60). Any other slot falls back
  to `skill/Skill_<monster name>_<slot>.ebd`. Normal attacks request
  slots 30 to 33, one per chain count (0x140411894, chain count from
  0x140403bf0). That caller maps family members to their `*_00` base ID
  first, and only those bases ship the files; appended IDs keep their own
  name. E&L keeps the normal attack in move slot 0 (148 of 153 monsters
  label it "... Attack" or "... Normal"), so each appended monster's
  slots 30 to 33 use its slot-0 runtime script. The probe established
  this by routing RESERVE_45_30..33 to Sterilize. Template-family scripts
  are wrong here: they made Flameu play Luard's normal attack.
- Runtime scripts drop every command whose cue has no verified binding.
  Previews keep source IDs for inspection only.
- The package audit checks every script the battle code can request and
  every auxiliary actor the scripts register (10004 + slot) through the
  staged Chara and CharaBase rows to model and motion archives. Sophie's
  CharaEffect rows are keyed by `CharaTag` (the row's CHARA name), and the
  stager writes them under the correct tags.
- Voices: the import appends boss clips to Logy's Series15000 bank.
  DuskStage mode serves that bank. Its voice IDs differ from the probe's.

### Remaining importer and runtime work

- [x] Verify table readers and bounds checks across the full decrypted
  code (376 references, 41 bounds patched, 8 kept).
- [x] Emit translated Sophie monster and skill records and install them
  through the additive runtime (verified live for Flameu).
- [ ] Verify phase transitions and original move selection live. The AI
  banks are bound, but their conditional rules are unverified.
- [ ] Stage intro actors and scripts through the importer.
- [ ] Calibrate SPD against E&L turn pacing.
- [ ] Map the dropped effect, tracer, sound, and motion cues.
- [ ] Run a fresh-import battle through victory, loot, return, and save
  reload. Repeat with a vanilla control encounter and two unrelated
  imports on Windows and Proton.
- [ ] Replace the probe overlays: native shader substitution in the
  importer, plus the field trigger and arena in the release flow.

### Runtime gaps

- Flameu's default battle model references five shaders registered in
  E&L's `Saves/shader/shader.xml` and absent from Sophie's registry
  (`CharaFraBODY`, `CharaFraHAIR`, `CharaFraSKIRT`, `CharaMTSt2O`,
  `CharaMTc2ATD`). The original five G1S files contain 96 validated DXBC
  shader programs between them. The DuskStage package overlays the
  probe's archives, which rename them to existing Sophie shaders
  (`probe_shader_substitutions`). The importer needs that substitution,
  or a compatible DX9 implementation, natively. The source G1H is
  `_H1G2200`, while Sophie's PC09A G1H is `_H1G0200`.
- E&L uses a `0x38`-byte formation at table RVA `0x754bc0`. Sophie reads
  `0x5c`-byte formations at `0x8d7560`. The source story event's selection
  among Flameu's five formations still needs tracing.
- The 15 EBDs use 70 opcodes under the existing splitter. A sample of 277
  native Sophie enemy EBDs has no observed examples for `0x7200001f`
  through `0x72000022`, `0x73000007`, `0x7300001c`, or `0x73000021`.
  Opcodes `0x72000023` and `0x73000062` occur with different operand
  counts. Shared opcode numbers need semantic checks before they can be
  mapped.
- Field action 27 dispatches through `0x253283` and calls `0x466160`
  (`FMStateGimmickForceEncount`). The Talk trigger calls `0x466160` with
  `DuskEncounter` in DuskStage mode (group 41 in the original probe).

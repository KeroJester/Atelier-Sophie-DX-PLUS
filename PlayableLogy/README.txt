========================================================================
  Atelier Sophie DX - Playable Logy Mod (10th Party Member Restoration)
  Windows & Linux / Steam Deck (Proton) - Easy Drag-and-Drop Mod
========================================================================

Restores Logy (PARTY_LOGIX, slot 9) as a TRUE 10th playable party member
using the engine's existing 12-slot party roster & save structure:
  - Keeps ALL 9 vanilla party members untouched!
  - Uses Logy's Atelier Sophie DX character model and skeleton
  - Uses battle animations retargeted from Atelier Shallie DX
  - Uses Logy's native Sophie DX portraits, battle HUD icons, timecard,
    nameplate, and battle cut-in
  - Zero .PAK modifications on disk (virtual PAK overlay at runtime)
  - Stores Logy's party and growth progress in a separate save companion file

------------------------------------------------------------------------
  EASY DRAG-AND-DROP INSTALLATION
------------------------------------------------------------------------

1. Copy these files/folders into your Atelier Sophie DX game folder
   (the same folder as Atelier_Sophie_DX.exe):
     - dinput8.dll
     - Mods/

2. WINDOWS:
   Just launch the game normally through Steam!

3. LINUX / STEAM DECK (Proton):
   In Steam -> Right-click "Atelier Sophie: The Alchemist of the Mysterious Book DX"
   -> Properties -> General -> Launch Options, set:

       WINEDLLOVERRIDES="dinput8=n,b" %command%

   Then launch the game normally!

------------------------------------------------------------------------
  HOW TO USE IN-GAME
------------------------------------------------------------------------

- Load any save (or start a New Game). With AutoRecruit = 1 (default),
  Logy automatically joins your party roster as the 10th party member.
- You can also press F9 in-game to recruit Logy at any time.
- Open Menu -> Formation to add Logy to your active 4-member battle party.
- At level 20, open the Growth menu and select Logy to spend Growth Points on
  stat bonuses and skill upgrades.
  Logy's base stats grow through level 20. At level 20, his base HP, ATK and
  DEF are 170, 99 and 85 before equipment and Growth Point bonuses.
- Each 2,500 Growth EXP earns one point. Leftover EXP carries over between
  battles. Save in-game to keep Logy's points, EXP and purchased ranks.
- To move or back up Logy with a save, copy the matching
  Mods/PlayableLogy/Saves/SAVE DATA##.logy.bin alongside your backup of the
  game's SAVE DATA##.pcsave. Restore each file to its original folder.

------------------------------------------------------------------------
  CONFIGURATION (Mods/PlayableLogy.ini)
------------------------------------------------------------------------

  Enabled = 1            (set 0 to disable without deleting files)
  ReplaceSlot = SLOT10   (default: True 10th Party Member; or set JULIO,
                          HAROL, etc. for slot-swap mode)
  AutoRecruit = 1        (1 = auto-join on save load, 0 = manual F9 only)
  LogyGrowth = 1         (1 = enable growth, 0 = view-only growth menu)

When loading an older save, the mod clears the known legacy growth flag
pattern if it appears in a battle or alchemy EXP field. Save normally after
verifying the rewards to retain that cleanup.

------------------------------------------------------------------------
  IMPORTING COAT ANIMATIONS FROM BLENDER
------------------------------------------------------------------------

Save the authoring project and close the game. From the game folder, run:

  Mods/PlayableLogy/tools/import_logy_blend.sh

It defaults to Logy-Coat.blend beside the game executable. Pass another
.blend path as the first argument, or add --action B_WAIT for one clip.
Use --dry-run to preview the changes. The importer evaluates coat IK,
replaces only edited coat tracks, and prints the archive backup location.

The project records its original archive checksums. The importer looks for
matching archives in the install and in Git history. Use --source DIRECTORY
if the project was built from a separate archive set. On Windows, use
blender --background Logy-Coat.blend --python-exit-code 1 --python
Mods/PlayableLogy/tools/logy_blender.py -- import as one command.

------------------------------------------------------------------------
  UNINSTALL
------------------------------------------------------------------------

Delete dinput8.dll and the Mods/ folder. No vanilla game files are ever modified!

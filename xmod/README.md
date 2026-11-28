# Gameplay options (xmod)

The Mod Options page (Triangle on the main menu's Configuration list) and the
difficulty, reward, battle speed and cheat rules behind it. The same C files
go into two builds:

- **The Linux PC build** (`pc/configure.py`) compiles `xmod/common` and
  `xmod/main` into the MAIN unit and `xmod/ov01` into OV01, like the game's
  own TUs. Game code calls them from a few `XENO_PC`-guarded lines:
  `calcResult` and `calcHitDmg` in `src/ov01/calc.c`, the battle loop in
  `src/ov01/entry_first_init.c`, and `subMenuSystemInit` /
  `subMenuSystemMain` in `src/main/menu_system.c`.
- **A patched PS2 disc** (below) for PCSX2, through code-cave hooks. The
  `#ifndef XENO_PC` wrappers at the end of each file are that build's hooks.

The matching build is not touched: `ninja gate` still has to pass.

## The PS2 disc build

### How it works

- `tools/mod/modbuild.py` compiles every `xmod/**/*.c` with the game's own
  compiler (`ee-gcc` 2.96, `-O2 -G0`). It links the result at `0x009A0000`,
  in free RAM between the end of the executable's `.bss` (`0x0099D910`) and
  the overlay slot (`0x00A00000`), so about 390 KB is available.
- The blob becomes a fifth `PT_LOAD` segment of `SLUS_204.69`.
- Each hook in `hooks.json` overwrites the first two instructions of an
  original function with `j <mod function>; nop`. When the hook names an
  `orig`, the build creates a stub that runs those two instructions and jumps
  back into the original body, so a mod can wrap a function instead of
  rewriting it. The build refuses functions whose first instructions branch,
  or that branch back into their own first two instructions.
- Game symbols come from `config/symbols/<unit>.txt`. Overlay symbols are
  available by plain name when only one overlay defines them, and always as
  `ovNN__name`. Mod code for an overlay only runs while that overlay is
  loaded, which is always true when it's called through a hook in that
  overlay.

Nothing in the original layout moves, so every pointer in the original data
stays valid.

### Build and make a disc image

```bash
python3 -B tools/mod/modbuild.py -DXMOD_DEFAULT_DIFFICULTY=2
python3 -B tools/mod/patch_iso.py <original.iso> <mod.iso> build/xmod/SLUS_204.69 build/xmod/OV01.OVL
```

Original save states don't work with the modded game. They restore memory
without the mod segment. Load from a memory card save instead.

## Current features

| File | Called from (PS2 hook) | Effect |
| --- | --- | --- |
| `main/options_menu.c` | `subMenuSystemInit`, `subMenuSystemMain` | "Mod Options" page: Triangle in the main menu's Configuration list |
| `ov01/battle_rules.c` | `calcResult` | EXP, T.Pts, E.Pts, S.Pts and money multipliers for the Difficulty / Bonus options |
| `ov01/battle_rules.c` | `calcHitDmg` | Hard: party takes 2x HP/EP damage. Cheats: infinite HP / EP, one-hit kill |
| `ov01/battle_speed.c` | `pauseProc` (replaced) | Battle speed 2x; hold or mash Circle/Cross during an attack for 4x |

The PC build adds a Controller row (PlayStation / Xbox / Nintendo Switch) to
the page. It is not stored in the save: it calls `pc/src/pc_buttons.c`, which
keeps one global setting (see "Controller layout" in `pc/README.md`).

The options are `XmodOptions` (`include/xmod.h`), stored in the 16 unused
bytes at `SaveData + 0x18`, so each save keeps its own settings. A save
without the magic byte gets the build defaults: `XMOD_DEFAULT_DIFFICULTY`
(0 Original, 1 Easy, 2 Normal, 3 Hard), `XMOD_DEFAULT_BONUS`, and
`XMOD_DEFAULT_CHEATS` (bits in `xmod.h`), all 0 unless given with `-D`.

Battle speed runs the battle loop's update steps (`battleSeq`,
`thinkProcessExec`, `objExec`, `ACT_update`, `sefExecEffect`, `MCamExec`)
extra times per frame, with the pad's pressed/repeated bits cleared so a
button press is only seen once. The M effect pool is drawn from the render
side and keeps its own pace, so some spell effects still play at 1x.

A hook without `orig` replaces the function, so its first instructions may be
branches (`pauseProc` is `jr ra; li v0,1`).

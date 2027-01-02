# Cheats

Support for the cheat databases of the PS Vita plugins [FinalCheat / VitaCheat][db], so that the
`*.psv` files those projects distribute can be used as they are.

## Using cheats

1. Put the database of a game in `<Vita3K data folder>/cheats/`, named after its title id
   (`PCSA00147.psv`). `.txt` is accepted as well, some databases ship that extension. A combined
   database covering many games at once (`cheat.db`) works too, see below. **Download cheat.db** in
   the cheat manager gets the one of [vita3k-patches][patches]. Downloading it again keeps the cheats
   that are on and their values, and leaves the previous file next to it as `cheat.db.bak`.
2. Open **Manage ▸ Cheats**, or right click a game in the app list and pick **Manage Cheats**.
   The cheat manager lists every game of the cheats folder, the running one first.
3. Tick the cheats to turn on. While the game is running they take effect immediately, otherwise
   press **Save** so that they are on the next time it boots. Selecting a cheat shows its details
   and its codes below the list, so what it writes can be checked before turning it on.
4. Some cheats have a value to pick, such as the multiplier of the experience. It is changed in the
   details, and takes effect immediately while the cheat is on.
5. **Save** writes the cheats that are on back to the file (as `_V1` markers) along with the values,
   so that they come back the next time the game boots.
6. Right click a cheat and pick **Edit Cheat...** to edit its part of the file. **Open Cheat File**
   opens the whole file in the default editor, and **Reload** reads it back. Neither needs a
   restart of the game.

A cheat written for another version of the game is marked with a warning, see
[Metadata](#metadata). It can be turned on nevertheless.

### Cheat search

While a game runs, **Cheat Search...** opens a window that finds the address of a value the way RPCS3 does: enter the
value (decimal, or hexadecimal with `0x`), pick its type and press **New Search**. Change the value
in game, enter the new one and press **Filter Results**, until only a few addresses are left.

- **Apply** writes the value typed in **Current value** to the selected address once.
- **Add as Cheat...** (or a double click) appends a `$0X00` write code keeping the address at that
  value to the cheat file of the game, creating `<title id>.psv` when there is none. It is on
  right away, and **Save** makes it start on boot.

Values are compared at their natural alignment, floats with a relative tolerance of 1e-5 so that
`3.14` finds `3.1400001`. Only allocated memory is scanned, and a first search keeps at most ten
million matches.

The **Enable cheats** checkbox is the master switch (`enable-cheats` in `config.yml`). Turning it
off stops every cheat and puts back the instructions the ARM write codes replaced.

Codes run once per vblank, the same way the plugins do on hardware. They only start once the game
has presented its first 60 frames: most databases write to heap addresses that the game has not
set up yet during boot, and writing there corrupts its allocator and hangs it.

## File format

```
# PCSA00147 Freedom Wars      <- first comment, shown in the cheat manager

_V0 Max Gold                  <- cheat, off until the user turns it on
$0200 81000000 3B9AC9FF

_V1 Max MP                    <- cheat, on as soon as the game boots
$3201 81000000 000008D8
$3300 00000000 3B9AC9FF
```

Every code line is `$XXXX AAAAAAAA BBBBBBBB`, where the four digits of the control word are
`<type><width/operator><related codes or pointer level>`. Width digits are `0` for 8-bit, `1` for
16-bit and `2` for 32-bit.

Codes that span several lines put one word per line, in the second field of the line. Databases
write the control word of those continuation lines either as `$0000` or as the marker of the block
(`$33`, `$88`, `$89`), so it is not looked at.

Lines starting with `#`, `;` or `//` are comments. Vita3K reads the ones described below, other
tools and older versions of Vita3K skip them, so a file using them keeps working there.

### Values the user can change

```
_V0 Experience multiplier
$A200 81234560 00004770
# Value: Multiplier = 10 (1..99)
$A200 81234564 0000000A
```

`# Value: <name> = <default> (<minimum>..<maximum>)` lets the user change the last field of the code
line below it. The line itself holds the current value, which is the only thing **Save** rewrites.

- The value is a signed integer when the minimum is negative, and a float with `, float` after the
  maximum: `# Value: Speed = 2 (0.5..4, float)`.
- Values with the same name in one cheat are one value, for a cheat that needs it in several lines.
- A code line holds a single value, a second one above the same line is ignored and logged.
- It works for the lines that write or compare a value: `$0`, `$4`, `$A`, `$D`, and the line that
  closes a `$3` or a `$7` block. Anywhere else the comment is ignored and logged.

### Metadata

```
# Title: Freedom Wars
# Region: US
# Version: 1.00
# NID: 0x1234ABCD
# Code Author: somebody

_V0 Max Gold
# This comment describes the cheat, it is shown along with it.
$0200 81000000 3B9AC9FF
```

They apply to the cheats below them, a `Version` or a `NID` further down replaces both. `NID` is the
one of the main executable, the same as in a patch file. When the file and the game both have a NID,
it decides whether the cheats were written for this executable. Otherwise the versions are compared,
where the field may list several (`1.00 / 1.03`), and one that is not clear (`Unknown`) counts as
matching. A mismatch is only a warning.

When a file holds cheats for several versions, the cheat manager lists them in a group for each
version. The groups for another version than the one of the game come last and start closed, and
**Enable All** leaves their cheats off. Cheats without a version or a NID are listed like any other.

## Combined databases

A database that carries every game in one file opens the codes of each with a `_S <title id>`
line, and Vita3K reads only the section of the game it is booting:

```
########################################
>>>Start Of VitaCheat Database (v0.1)<<<
########################################
_S PCSA00008
_V0 inf.HP
$3002 81F254C0 00000014
$0000 00000000 000005D3
$0000 00000000 00000047

_S PCSA00009 Game Name
_V0 inf.Money
$0200 82CF52A8 000BDE31
```

The metadata and value comments described above work inside a section too, and apply to that section
only. Without a game name on the `_S` line, `# Title:` names the game in the cheat manager.

Such a file is looked up by its `.db` or `.txt` extension, and a file named after the title id
takes precedence over it. Saving rewrites only the `_V` markers and the changed
values of that game's section, the other sections are left untouched.

## Supported code types

| Type | Layout | What it does |
| --- | --- | --- |
| `$0X00` | `<address> <value>` | Write `value` at `address`. |
| `$3X<level>` | `<address> <offset>`, then one line per further offset, then one line with the value | Follow `level` pointers from `address`, adding one offset at each step, then write the value. Up to 5 levels. |
| `$4X01` | `<address> <value>` + `$<count> <address gap> <value gap>` | Repeat the write `count` times, stepping the address and the value by their gap. |
| `$5X00` | `<destination> <source>` | Copy the value at `source` to `destination`. |
| `$7X<level>` | a `$3` block whose closing line is `$77XX`, then `$<count> <address gap> <value gap>` | Follow the pointers as `$3` does, then repeat the write as `$4` does. |
| `$8X<level>` + `$8<4\|5\|6><level>` | each block is a `$3`-style chain closed by a `$88` / `$89` line | Same as `$5`, with a pointer chain on both sides. The first block is the destination. |
| `$AX00` | `<address> <instruction>` | Patch guest code (X is `1` for a 16-bit and `2` for a 32-bit instruction). The original instruction is restored when the cheat is turned off. |
| `$B2<module>` | `0000000<segment> 00000000` | Make the addresses of the following codes relative to a segment of the main executable (module `00`), so that one cheat works across game versions. |
| `$C2<codes>` | `<pad type> <button mask>` | Run the next `codes` codes only while the buttons of `mask` are held. The mask uses the `SCE_CTRL_*` values, e.g. `0x300` for L+R. |
| `$DX<codes>` | `<address> <value>` | Run the next `codes` codes only when the comparison holds. X selects both the comparison and the width: `0`-`2` `==`, `3`-`5` `!=`, `6`-`8` `>`, `9`-`B` `<`. |

The related count is a number of **codes**, not of lines, so a multi-line pointer write below a
condition is skipped as a whole. A count of `00` guards the single code right below.

## Not supported

- **Pad types.** `$C2` ignores the pad type field, Vita3K exposes a single virtual pad whatever
  the physical controller is.
- **`$B2` modules other than `00`.** How VitaCheat numbers the modules loaded after the main
  executable is not documented, so such a cheat is marked as not interpretable instead of patching
  a module that may be the wrong one.

[patches]: https://github.com/Vita3K/vita3k-patches
[db]: https://github.com/r0ah/vitacheat

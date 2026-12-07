# cube

A Minecraft block and item model viewer and editor, written in C and driven over a Unix
socket, made for AI agents that model and texture blocks without running the game.

It works directly in Minecraft's own formats (block model JSON, PNG + `.png.mcmeta`,
blockstates, `items/`) in a resource-pack layout, reading your project first and vanilla
second, and writing only to your project. On top of viewing and editing it can:

- show any vanilla or custom model, blockstate configuration or item, including animated
  textures;
- build multi-block scenes (your blocks next to vanilla ones) with hidden faces culled and
  approximate in-game lighting: sky and block light, smooth lighting, ambient occlusion;
- render any view to PNG, every blockstate configuration to one labelled sheet, and
  animations to tick sheets, GIFs and brightness timelines (regular blink or flicker?);
- check a whole project strictly, the way the game loads it (missing models and
  textures, textures outside the atlases, undefined texture slots, states without a
  variant, ignored keys, bad animation frames); vanilla 26.3 checks clean;
- lint texel density (16 texture pixels per block on every face) and texture style
  against the 1,229 vanilla 16x16 block textures;
- make items: 16x16 textured items or 3D models, with display presets for how they are
  held (handheld tools, bow, crossbow, trident, spyglass, block, pistol, rifle, ...), a
  sprite in the inventory and a 3D model in the hand, and every block's item chosen
  explicitly (block model or sprite);
- render an item everywhere players see it: first person with the hotbar, third person
  on a player, inventory slots, the ground, an item frame, the head. Checked against the
  26.3 game: first person, inventory, frame, ground and third person match it;
  flags first-person items that float above the bottom edge (no vanilla item does);
- lint item sprites against vanilla's 823 (outline, light direction, colours, alpha) and
  show any texture's palette as ramps to borrow;
- resize and quantize textures, export blockstate families, and turn a scene into
  in-game `/setblock` commands.

## Build

Needs a C compiler and zlib. SDL2 is optional (without it, cube runs headless only).

```
make
cube assets fetch     # extract vanilla models/textures from a local jar or Mojang
```

## Use

```
cube serve --headless --project path/to/src/main/resources &
cube show block oak_stairs facing=east
cube render /tmp/view.png 800 600
```

- `cube -h`: the command reference.
- `cube brief` ([BRIEF.md](BRIEF.md)): the standing brief for modelling work: quality
  bar, workflow and lessons. Agents read this first.
- `cube style`: the texture rules, with vanilla's numbers.

Built and tested against Minecraft Java 26.3 assets on Linux and macOS.

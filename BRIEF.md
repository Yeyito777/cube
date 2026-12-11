# cube brief: Minecraft blocks and items that look vanilla, made without running the game

Read this before any Minecraft modelling or texturing done with cube. It is the standing
brief: the quality bar, the workflow and the lessons that made it work. A task only needs
to say what to build; everything here applies unless the task says otherwise.
`cube -h` is the command reference, `cube style` the texture rules with vanilla's numbers.

## The bar

Your blocks and items must look like they belong in vanilla Minecraft. Put next to vanilla blocks,
nobody should be able to tell they are modded from their art style: the same pixel scale
on every face, the same kind of palette, shading and texture style as vanilla. They must
still read clearly as what they depict. They are judged in a real world, next to vanilla
blocks, in daylight and in their intended lighting.

Do not launch the game (client, server or headless). It is too heavy; cube's scenes,
lighting, renders and lint replace it. Compiling a mod is fine.

## Setup

```
export CUBE_SOCKET=/tmp/cube-$NAME.sock            # your own socket
cube serve --headless --project DIR                  # run it in the background
```

No way to keep a background server (a sandbox)? `cube run --project DIR COMMAND` runs one
command without a server, and `cube run --project DIR < lines` runs several in order (a view
set up with show/light/camera, then render).

DIR is the resource root you are editing: a mod's `src/main/resources` or a resource
pack. Everything you write lands there in Minecraft's own formats. Vanilla assets come
from `cube assets fetch` (once per machine). Look at renders with your image viewer
(the Read tool); `cube render PATH W H` writes the current view.

## Workflow

1. **Pick vanilla references first.** For each new block choose 1-3 vanilla blocks of a
   similar material (wallpaper: smooth sandstone, birch planks; concrete: stone,
   andesite, tuff; rusty metal: iron block, copper). Run `cube texture stats` on them and
   look at them big (`cube texture view ID PATH --scale 16`). Borrow their palette
   structure: how many shades, how far apart, how they cluster.
2. **Make textures with a script** (Python + PIL/numpy is fine) so you can regenerate.
   16x16 per block face, a small hand-picked palette (3-6 shades of one hue + 1-2
   accents), shapes built from whole pixels. Let the pattern carry the look, not noise:
   the best results used a palette range as narrow as sandstone's, with a faint 1 px
   pattern doing the work.
3. **Write models and blockstates** as JSON in the project (by script or `cube model
   set`). Every face's uv span equals its size in model units (16 px per block). Small
   parts use their own small region of a 16x16 sheet. Look at each model from several
   angles, and at every blockstate configuration in one sheet: `cube render states PATH
   NAME` (fix some properties or `--vary` a few when there are hundreds). Look at
   below-facing details from below (`--angle 30,-35`).
4. **Check and lint.** `cube check`: the strict pass over every file the way the game
   reads it (missing models and textures, undefined `#slots`, states without a variant,
   ignored keys, bad animation frames, missing items/lang entries). Target: 0 errors,
   and every warning fixed or explained (a block with no item needs no items/ file).
   `cube lint project`: 0 faces off 16 px/block and no texture flagged
   off-style. A remaining lint flag is fine only when it is deliberate and you can say
   why (a lens lattice, a 2-colour needle).
5. **Look at it the way a player will.** Build a scene (`cube scene load -`) with your
   blocks next to their vanilla references, `light on`, camera at eye height (about 1.6
   blocks above the floor, fov 70), 3-8 blocks away. Make three kinds of view:
   - a daylight line-up: your blocks beside the vanilla references, side by side;
   - the intended setting (a room, a corridor) in its own lighting;
   - close-ups of every interesting joint or detail.
   Read every render critically: what gives it away as modded? Fix, re-render.
6. **Keep a short log** of each check pass and what it caught. It tells the next person
   what was tried.

Ten passes is normal. The first passes always catch the same things: noise that reads as
gravel or TV static, a detail repeated on every block, faces too dark, wrong pixel size.

## Lessons (each cost someone an iteration)

- **Repetition gives it away.** A feature that appears on every block turns a wall into
  a grid. Use weighted random variants in the blockstate (several textures, or random
  `y` rotation for floors), keep stains and damage rare (1 block in 5-15), and put
  per-run details on a schedule: a pipe gets a flange at joints, bends and every ~4
  blocks, not on every block (that looks like a ladder). Judge tiling with a filled
  wall or floor in a scene: scenes mix weighted variants by position like the game does
  (a single `show block` shows only the first).
- **Wet and shiny is a few pixels.** Glints, drips and water highlights must be sparse
  and small, or they read as white specks. Darken a soaked surface; don't spray it with
  highlights.
- **Glowing parts:** put `"light_emission": 15` on the glowing elements, and on faces that
  point down add `"shade_direction_override": "up"`. 26.x ignores the old `"shade":
  false`, and down faces otherwise render at 50%. The light the block casts is the
  block's luminance in code; model emission only brightens its faces. In a cube scene,
  give the placement `--light N` to see its light.
- **Transparency:** 26.x picks the render layer from the texture's alpha (only 0/255 =
  cutout, partial alpha = translucent); no render type field is needed. Keep translucent
  parts light, or they turn the thing behind them grey.
- **Animations that should feel irregular** (flicker, buzz, drips) need an explicit
  `frames` list with uneven `time`s, plus 2-3 variants with different schedules picked
  per position, so neighbours never sync. A uniform blink looks fake. `cube texture
  timeline ID PATH` graphs brightness over time and says whether it reads as a regular
  blink or a flicker; `cube render ticks` and `cube render gif` show the block itself
  animating.
- **Do not bake lighting** into textures beyond 1 px bevels and small dents. The game
  shades faces (top 1.0, N/S 0.8, E/W 0.6, bottom 0.5) and adds smooth light and AO.
- **Small rotated details** (valve spokes, gauge needles) are fine at any angle in 26.x;
  give them their own uv region at 16 px/block like everything else.

- **Square texels on every face.** A uv span must keep the face's proportions: a 16x9 px
  pipe side takes a 16x9 slice of the texture, not all 16x16 (that squashes every texel into a
  bar, and players notice). `cube check` warns from 1.55x; `cube lint block` lists every face's
  px/block. The only exception is a one-texel strip painted across a face as a flat colour.
- **No two faces in one plane.** Faces that lie flush, face the same way and overlap flicker in
  game (z-fighting): a post flush with the beam it crosses, goods sitting exactly on a deck
  plane, a decal 0.01 px off its body. Trim one so they only meet at an edge, drop the face
  the other hides, or set one back by at least 0.1 px (0.01 px flickers from about 23 blocks
  away). `cube check` finds them in every variant and multipart combination; `cube zfight` lists
  them for what is shown, including seams between blocks in a scene (`--between`).
- **Hitboxes match the model.** A block that looks solid must stop the player where it is drawn:
  a metal fixture with `noCollision()`, or a full-block collision around a 4 px pane, reads as a
  bug the moment someone walks into it. Give it a collision shape built from the model's boxes
  (big parts; dials, screws and brackets can stay out), an outline that covers the model, and
  tag only what is meant to be passable (a secret wall, a lamp out of reach). The game knows
  the shapes, so the mod dumps them (one JSON line per state) and `cube shapes FILE` compares;
  vanilla is clean, and its exceptions say what "on purpose" looks like: you sink into powder
  snow and cauldron contents, a flower pot's plant and a fence's gap under its rail.

## Items

Every item is a choice, made explicitly; `cube item presets` lists how items can be held.

- **Blocks:** each block's item is either its block model (stone, stairs; fences and walls
  use an inventory model) or a flat sprite (doors, kelp, lanterns). `export` requires
  `--item block|flat|none`, and `cube item block NAME block|flat` sets it later.
- **Textured items** are 16x16 sprites, no exceptions, extruded 1 px by the game:
  `cube item new ID flat [TEXTURE] --display PRESET`. Follow `cube style` (the Items part):
  a same-hue dark outline, light from the top left, about 10 colours, alpha only 0/255.
  Start from a vanilla item of the same material: `cube texture palette
  minecraft:item/iron_ingot` gives its ramp, and `texture quantize ID N --palette-from`
  pulls a draft into it.
- **3D items:** write the model (elements, like a block model) and pick how it is held:
  `cube item new ID model MODEL --display PRESET`. Add `--flat TEXTURE` to show a sprite in
  the inventory, on the ground and in frames, and the 3D model only in the hands (vanilla's
  spyglass and trident work this way). Each preset expects the model in a set pose (see
  `item presets`): guns in side profile facing south, barrel to +X, sights up (pistols 16 px
  long, rifles 32 px from x -8 to 24); tridents and staffs upright, tip up, y -15..16,
  centred on x 8, z 8; tools like the sprite, diagonally in the XY plane.
  Two shortcuts for 3D items: `cube model extrude` turns side-profile sprites (one per
  thickness: frame 2 px, cylinder 4 px) into the model, so it matches the icon exactly
  and only the edges are left to paint; `cube model uvpack` gives every face of a
  hand-built model its own region of one sheet at 16 px per block and lists the regions,
  so faces can be painted by script.
- **Look at every context:** `cube render item PATH NAME` draws first person with the
  hotbar (both hands), third person on a player, inventory slots at 1x-10x, the ground, an
  item frame and the head. First person, inventory, frame, ground and third person were
  checked pixel by pixel against the game. Several items in one call give a row each:
  put yours next to vanilla ones (`render item PATH mymod:pistol,crossbow`). Judge first person hardest, since it is on screen
  the whole time an item is held: the item sits in the lower right, does not cover the
  crosshair, and things that aim point at it. It must also run off the bottom edge of the
  screen: there is no arm in first person, so every vanilla item (all 1,595 cube draws) is
  cut by the bottom edge, which hides where a hand would be. The part a hand holds (a
  grip, a handle, a stock) goes off screen; a free end (a blade, a magazine) may show. The
  render line says how far below the edge the lowest pixel is, and `cube check` warns about
  an item that floats. Showing a hand or an arm needs code (a mod's renderer), which cube
  cannot preview. Fine-tune with `cube item display ID CONTEXT
  rotation=... translation=... scale=...` and render again. `cube item get ID` shows what
  each context draws and with which values.
- **The left hand is mirrored by the game** (translation x, rotation y and z negated). An
  item that must point forward in either hand (a gun) needs its own lefthand values; the
  presets already have them. Always look at both hands.

## Entities

Mobs and other entities are box models rigged the way the game builds them in Java (parts with pivots,
cubes with box UV, keyframe animations). cube keeps them as JSON (`assets/NS/cube/entity/NAME.json`,
`cube -h` has the format), draws them exactly like the game's model code, and `entity export` writes the
Java model and animation classes. Every vanilla mob is there to compare with (`cube entity list`).

- **Model space is the game's:** pixels, y DOWN, the ground at y 24, the front facing -z, +x on the
  creature's left. A part's cubes are placed relative to its pivot; children relative to the parent. Put
  pivots where the joint is (shoulder, hip, neck), or rotations swing from the wrong place.
- **Start from vanilla references.** `cube render entity PATH yours,minecraft:zombie,minecraft:warden`
  lines yours up with them at the same scale; `cube entity get minecraft:spider` shows how vanilla builds a
  shape. Size matters most: `entity info` and the sheet's scale view give the size in blocks next to the
  player. Keep a mob inside the room it lives in.
- **One texel per model pixel, always.** Box UV does this by itself: whole-pixel cube sizes, no part
  `scale` and no renderer `scale` to make something big (vanilla's giants, the warden and the ravager, are
  built at 1:1). Thin parts (wings, fins, tendrils) are 0-thick planes, like the warden's ribcage.
- **Texture by script.** `entity uvpack` lays out every cube (mirrored left/right twins share their
  region, like vanilla legs) and keeps painted pixels when you repack; `entity faces` lists each face's
  rectangle named for the creature (front = its face); `entity map` shows the layout big. Paint with
  numpy+PIL from those rectangles, or block colours in fast with `entity paint`. Borrow palette structure
  from a vanilla mob of the same material (`cube texture palette minecraft:entity/zombie/zombie`). Mob
  textures shade more than blocks (darker undersides and seams, lighter top edges) but still read as a few
  flat ramps, not noise. `cube lint texture ns:entity/...` scores the texels your faces use against
  every vanilla mob sheet.
- **Glowing eyes** go on a separate `glow` texture (transparent except the glowing pixels), drawn full
  bright over the model like spider and enderman eyes. It is the only way to see something in the dark.
- **Animate with keyframes** (`animations`: rotation degrees, position pixels with +y up, scale
  factors; linear or catmullrom). The export plays `walk` from the walk cycle and every other
  animation from its own AnimationState, so the mob's code chooses what runs. `cube show entity ID
  --anim walk` then `render ticks` / `render gif` shows the motion; check feet don't slide through the
  floor and joints don't open gaps. `entity size ID --anim A` gives the extent at every tick (does it fit
  the corridor at its widest?); `entity seam ID A B` shows whether B starts where A ends (one-shot
  animations that follow each other must join); `entity mirror ID SRC DST` makes the other-side version.
- **Judge it where it lives.** `scene entity X Y Z ID --yaw D --anim A --time S` stands it in a scene,
  lit by the light at its eyes, with its shadow; `light fog` adds the dimension's fog. Look from the
  player's eye height at the distances it will be met, in its real light, including the dark.
- `cube check` validates entity files (uvs off the sheet, texels shared by accident, see-through faces,
  faces of different cubes in one plane that flicker, animations naming missing parts, texture size
  mismatches).

## What cube does not do, and what to use instead

- **Block logic** (connections, shapes chosen in code): cube shows blockstates and
  `cube check` validates the files, but neither runs code. Mirror the rule in your scene
  script to place connected pieces, and test the Java in a unit test: bootstrap
  Minecraft and run the connection code on a tiny fake world (a `BlockGetter` over a
  map). Registering test blocks needs the frozen block registry unlocked by reflection.
  The test also knows the block's real property values, which `cube check` can only
  infer from the blockstate file.
- **Particles, sounds, the exact random-variant choice**: not shown.
- **Entity behaviour in code:** AI, hitboxes in the world, code-driven poses (vanilla mobs' walk cycles,
  arm poses and head look are Java in setupAnim, so `show entity minecraft:zombie` stands in its rest
  pose), hurt flashes, armour layers. Exported models are only the model and its keyframe animations; the
  entity type, renderer and spawning are code to write.
  Say so in your report rather than guessing.
- **Item behaviour in code:** arm poses (aiming a charged crossbow, two-handed holds),
  swing, equip and use animations, recoil, the enchantment glint. cube shows the resting
  hold; for `condition`/`select`/`range_dispatch` item definitions it shows the fallback
  and says so in its notes. Code-drawn items (chests, banners, shields, beds, heads) show
  only their base model; the trident is drawn.

## Handing over

- `cube scene commands` turns your scene into `/setblock ~X ~Y ~Z ...` lines for the real
  world, so the in-game build is the same thing you checked. Leave out properties the
  game computes itself with `--drop` (e.g. `--drop north,south,east,west,up,down` for
  connections); it recomputes them on placement.
- Report what you made (files), the check and lint summaries, the render paths you judged by, what
  you could not check without the game, and which cube features helped or were missing.

# Mods

Mods change the game without touching its files. Each game has its own list, on the launcher's **Mods** page.

## Playing with mods

1. Choose the game in the strip under the header and open **Mods**.
2. Click **Install mod from ZIP...** and pick the mod's ZIP. It appears in the list, turned on.
3. Press **PLAY**.

**Off** and **On** turn a mod off without deleting it, and **Remove** deletes it. When two mods change the same file,
the one higher in the list wins; **Up** and **Down** move it. Choosing a ZIP with the name of an installed mod updates
it.

A mod can also be put in place by hand: one folder for each mod in `mods/mua1`, `mods/mua1-gold` or `mods/mua2`, next
to the program (next to the AppImage on Linux). **Open mods folder** opens it.

Some mods carry a program of their own, a plugin. The list says "runs its own code" and they start turned off, because
a plugin has the same access to your PC as any other program. Turn one on only if you trust where you got it.

The first start after a change in the mods takes a little longer, while the changed packages are put together. If the
game misbehaves, turn the mods off first; the log names every mod in use.

## Making a mod

A mod is a folder with files at the same paths the game uses:

```
My mod/
  mod.toml              optional
  readme.txt            files at the top are notes; the game never sees them
  actors/0301.igb       replaces the game's actors/0301.igb
  data/shared_powerups.xmlb
  plugins/my_mod.dll    optional native plugin for Windows
  plugins/my_mod.so     and for Linux
```

Zip the folder, or its contents. Upper and lower case don't matter. `mod.toml` describes the mod in the list:

```toml
name = "My mod"
version = "1.0"
author = "Your name"
description = "What it changes, in a line."
game = "mua1-gold"   # mua1, mua1-gold or mua2; the launcher refuses the mod for another game
```

Where each file goes is worked out from its path:

- **A file on the disc**, such as a movie or a sound bank, is replaced whole.
- **A file inside the game's archives** (`z/assetsfb.wad` in Marvel Ultimate Alliance; `z/assetsfb.zip`,
  `muadlc_content.zip` and `muadlc_titleupdate.zip` in Gold Edition) is replaced there **and inside every `.fb` package
  that carries a copy**. Hero models exist only in those packages, some in several; a mod just brings
  `actors/0301.igb`.
- **A file the game doesn't have** is added: loose when its folder is on the disc, otherwise to the main archive. The
  log says so, which also helps to find a misspelt path.

Marvel Ultimate Alliance 2 keeps most of its data in `.pak` files. Those can only be replaced whole.

Files must be in the Xbox 360 version's formats. Files from mods of the old PC version are not converted; models and
textures in particular are stored differently there.

The game's files are only read. The changed packages are kept in the game's cache folder, in `mods`, and made again
when a mod or the game's archive changes.

## Plugins

A plugin is a 64-bit library that exports `mua_mod_start`, declared in [`src/mod_api.h`](../src/mod_api.h). That header
is plain C and stands alone; copy it into your project.

```c
#include "mod_api.h"

int mua_mod_start(const MuaModHost* host) {
  host->log(host, "hello");
  return 0; /* anything else: this plugin does not run with this game or version */
}
```

`MuaModHost` gives the game's key, the port's version, the mod's folder, a folder for its settings, guest memory
(big-endian) and the native code of a recompiled function by its guest address. Addresses differ between the three
games, so check `host->game`.

The library is loaded before the graphics and input systems start; `mua_mod_start` is called once, on the main thread,
before the game's code runs. Libraries in subfolders of `plugins` are not loaded by the port. The port has no hooking
library: a plugin that patches functions brings its own.

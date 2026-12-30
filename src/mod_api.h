/* The interface between the port and the native plugins of mods (docs/mods.md). Plain C and self-contained, so a mod
 * can copy this one file. Later versions only add members at the end of MuaModHost: check `size` before using one
 * that is newer than MUA_MOD_API_VERSION 1. */
#ifndef MUA_MOD_API_H
#define MUA_MOD_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUA_MOD_API_VERSION 1

#if defined(_WIN32)
#define MUA_MOD_EXPORT __declspec(dllexport)
#else
#define MUA_MOD_EXPORT __attribute__((visibility("default")))
#endif

/* Valid until the program ends. Text is UTF-8. */
typedef struct MuaModHost {
  uint32_t api_version; /* MUA_MOD_API_VERSION of the port */
  uint32_t size;        /* sizeof(MuaModHost) of the port */
  const char* port_version;
  const char* game;     /* "mua1", "mua1-gold" or "mua2" */
  const char* mod_dir;  /* the mod's own folder; replaced when the player installs a new version */
  const char* data_dir; /* a folder for the mod's settings and logs, kept when the mod is updated */
  uint8_t* guest_memory; /* guest address 0; guest memory is big-endian */
  /* The native code of the recompiled function at a guest address, void(PPCContext*, uint8_t* guest_memory), or null
   * when no function starts there. */
  void* (*guest_function)(uint32_t guest_address);
  /* Writes a line to the port's log, under the mod's name. */
  void (*log)(const struct MuaModHost* host, const char* text);
} MuaModHost;

/* Exported by every plugin. Called once, on the main thread, when guest memory is mapped and before the game's code
 * runs. Return 0 when the plugin works with this game and port version; anything else is logged and the game starts
 * without it. The library itself is loaded earlier, before the graphics and input systems start, and is never
 * unloaded. */
MUA_MOD_EXPORT int mua_mod_start(const MuaModHost* host);
typedef int (*MuaModStart)(const MuaModHost* host);

#ifdef __cplusplus
}
#endif

#endif

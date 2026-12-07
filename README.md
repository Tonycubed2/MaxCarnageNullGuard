# Maximum Carnage Null Guard

SKSE plugin for [Maximum Carnage](https://www.nexusmods.com/skyrimspecialedition/mods/43494).

Nexus page: https://www.nexusmods.com/skyrimspecialedition/mods/183610

## What it fixes

**1. Null-pointer crashes in Maximum Carnage's gore effects (since v1).**
Bisection, creature effects, reanimating gored bodies and so on read actor 3D nodes. When a node
is null at the moment the effect fires, the game crashes to desktop. A vectored exception handler
catches a near-null access violation (address below `0x10000`) whose faulting instruction is in
`maximum-carnage.dll`, unwinds with that DLL's own unwind tables to the first caller outside it,
and resumes there. That one gore effect is skipped; the game keeps running. No fixed offsets.

**2. Gored corpses twitching forever (since v1.1, RagdollFilterFix).**
Maximum Carnage's limb code writes a plain `4` into a cut bone's collision filter, wiping the
ragdoll's group and bone bits, so the cut bone collides with its own ragdoll neighbours every
physics step. The 3 writes are found by bytes (`add rax,4Ch` then `mov dword ptr [rax],4`) and
patched to set the same layer the game's way, keeping the ragdoll's bits. On Skyrim AE the change
is then committed to the physics world on the main thread (Address Library ID 77794).
If the sites don't match exactly, nothing is patched.

## v2: no more "failed to open address library file"

CommonLib's `SKSE::Init()` always loads the Address Library and stops the game if it can't.
The CommonLib build used here only counts a game as AE when its minor version is 6, so on
Skyrim 1.7.x it looks for the wrong file. Players missing the Address Library hit the same stop.

v2 checks the file first, the same way `SKSE::Init()` loads it:

- Loads cleanly and the game version matches the one SKSE reports: everything runs exactly as v1.1.
- Otherwise the game still starts. The null guard and the limb filter fix still run; only the
  limb physics re-commit (the one Address Library address) is off. The log says why.

## Limits

- A crash whose faulting instruction is in `SkyrimSE.exe` (engine code Maximum Carnage called) is not caught.
- A crash on a Maximum Carnage worker thread (limb detach runs through `std::thread`) is not caught.
- Skipping an effect skips the C++ destructors of the aborted Maximum Carnage frames. This only
  happens on what would otherwise be a CTD.

## Requirements

- SKSE64
- Maximum Carnage
- Address Library for SKSE Plugins (recommended; without it the limb physics re-commit is off)

## Log

`Documents\My Games\Skyrim Special Edition\SKSE\MaxCarnageNullGuard.log`

## Build

Visual Studio 2022 with vcpkg (CommonLibSSE-NG through the `commonlibsse-ng-fork` port).
In the x64 Native Tools Command Prompt for VS 2022:

```
cd /d C:\dllmaker\MaxCarnageNullGuard
```

```
cmake --preset build-release-msvc
```

```
cmake --build build/release-msvc
```

Output: `build\release-msvc\MaxCarnageNullGuard.dll`

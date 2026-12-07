---
trigger: always_on
---

# POLICY FOR FXSERVER ENGINE BINARIES (ASSET ESCROW & SERVER STABILITY)

## 1. PROTECTED BINARIES (STRICT NO-REPLACEMENT IN `_artifacts`)
NEVER recompile or deploy replacement builds to `_artifacts` (Windows `.dll` or Linux `.so`) for FXServer binaries that contain or interface with proprietary Cfx.re Asset Escrow / `svadhesive` decryption hooks (`pUndumpHook`, `EscrowComplianceData`, `adhesive`):
- `svadhesive.dll` / `libsvadhesive.so`
- `citizen-server-impl.dll` / `libcitizen-server-impl.so`
- `citizen-scripting-lua.dll` / `libcitizen-scripting-lua.so`
- `citizen-resources-metadata-lua.dll` / `libcitizen-resources-metadata-lua.so`
- `citizen-scripting-core.dll` / `libcitizen-scripting-core.so`
- `CoreRT.dll` / `libCoreRT.so`, `libnode22.dll` / `libnode.so`

Recompiling these from the open-source GitHub tree drops proprietary decryption/compliance hooks and breaks Asset Escrow resources (`syntax error near '<\1>'`) or server startup/auth.

## 2. ALLOWED MODULAR BINARIES
Building and deploying open-source components that do NOT contain or require proprietary `svadhesive` / `pUndumpHook` / `EscrowCompliance` hooks IS ALLOWED (both to `code/bin/...` and to `_artifacts`), provided the target artifact binary is verified not to rely on those hooks and keeps ABI compatibility with stock `_artifacts`:
- `citizen-server-state-fivesv.dll` / `libcitizen-server-state-fivesv.so` (OneSync / `ServerGameState` natives & sync layer — verified clean of Escrow/`svadhesive` hooks).
- Other standalone open-source server modules only after confirming the stock `_artifacts` binary has no `svadhesive` / `pUndumpHook` / `EscrowCompliance` symbols or `svadhesive` `NEEDED` dependency.

Before replacing any allowed binary in `_artifacts`, create/preserve a `.bak` backup of the stock file and verify the build compiles cleanly without breaking escrow resources. Otherwise, implement changes in sidecars or resource scripts (`bl-base`, `bl-vehicles`, etc.).

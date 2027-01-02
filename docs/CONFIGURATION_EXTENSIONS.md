# Configuration and shader-extension framework

## Versioned configuration

`hub/src/config.rs` validates local settings RPCs. `settings.schema` returns
schemaVersion 1, registered types, defaults, numeric bounds, enum choices and
three built-in profiles. Unregistered keys retain bounded scalar compatibility;
they are not advertised as typed. Keys are limited to 128 ASCII identifier
bytes; values to 4096 bytes with no NUL. Arrays/objects are rejected as scalars.

Booleans normalize to the existing `1`/`0` convention. Numbers must be finite
and within actual player setter bounds. Legacy shader aliases normalize to
current names. `settings.get` adds schemaVersion without removing fields. This
schema is not a credential store. Malformed writes return real errors.

`settings.apply` accepts `params: {schemaVersion: 1, values: {key: value, ...}}`.
All entries validate before storage. `LibraryDb::apply_settings` uses one SQLite
transaction and prepared statement; a mid-batch database error rolls back every
change. Settings updates commit atomically before in-memory state is exposed.
Tests cover malformed batches, a real SQL abort trigger and database reopen.

`settings.apply_profile` accepts `params: {schemaVersion: 1, profile: name}`:

- `balanced`: enhancements off, shaders none, interpolation off; 64/192 MiB
  local/remote requested demux budgets.
- `battery`: enhancements off, shaders none, interpolation off; 32/64 MiB
  budgets. Reduced requested work is not a measured energy claim.
- `quality`: enhancements on, ArtCNN-lite, interpolation off; 64/192 MiB
  budgets. Runtime capabilities and memory policy still govern use.

`playbackProfile` records the last applied profile, not a permanent lock. Manual
edits can change individual settings. Profiles are atomic storage updates, not
atomic GPU graph transitions. The settings page calls the real
`HubClient::applyPlaybackProfile`; on success it refreshes settings and Main.qml
applies the player/cache properties through the existing restoration path.
No unmanaged audio reconfiguration is introduced.

## Declarative GPU shader extensions

The supported extension is a shader-chain manifest, not an executable plugin,
Lua/JS host, native library loader, online installer or provider stub. Place the
manifest and its independently licensed `.glsl`/`.hook` files in
`XDG_DATA_HOME/lumacinema/shaders` (`Player.customShadersDir`).

```json
{
  "schemaVersion": 1,
  "kind": "shader-chain",
  "id": "local.identity",
  "name": "Local identity shader",
  "permissions": ["gpu-shader"],
  "shaders": ["identity.glsl"]
}
```

`ShaderChainManager::loadExtension(manifestPath, customShadersDir)` validates
the manifest against the custom shader directory so its validated shader list
can be passed to the existing ordered custom-shader transport for
embedded/external mpv. Only the
explicit `gpu-shader` permission is accepted; no network/filesystem or process
execution permission is granted. This is user opt-in GPU code, not a GPU
time/memory sandbox or signature system. Authors retain license obligations;
no GPL/AGPL reference-project source is imported.

Limits: manifest 64 KiB, ID 64 characters, name 128 characters, 1–32 distinct
assets of at most 16 MiB each. Paths, traversal, NUL, newline and mpv list
separators are rejected. Canonical paths must remain inside the shader
directory, including symlink targets. Assets must exist and be readable.

`video.shaderExtensionId` reports manifest selection with state `selected`, not
proof of compilation, GPU execution or visual correctness. Manual toggle,
reorder/clear or removal of an active file clears that identity. Preset/custom
composition and SSim downscaling remain governed by `ShaderChainManager`. A
dedicated chooser UI, executable/provider add-ons, signing and isolation remain
later work.

## Remaining contracts

Audio bridges/latency/bypass interfaces remain intact; further audio detail is
deferred by the latest amendment. Plex (`hub/src/providers/plex.rs`),
Navidrome/OpenSubsonic (`hub/src/providers/subsonic.rs`), and remote/online
subtitle search & download (`hub/src/providers/subtitles.rs`) are wired in the
hub. Protocol-aware SMB/NFS/SFTP delegation, executable/provider add-on
signing/isolation, lyric rendering, and full configuration migrations remain
reserved and require separate real implementations and validation. Reserved
interfaces are not advertised as working backends.

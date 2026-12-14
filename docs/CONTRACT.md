# CjBridge — bridge contract

Written before the code, in the shape `universal-modder`'s
`knowledge/techniques/bridge-contracts-ownership-units-and-lifecycle.md` asks for. Every change is
checked against this file. Numbers marked *(chosen)* are picked for feel; numbers marked
*(measured)* come from the code or a log.

## 1. Route and versions

| Thing | Value |
|---|---|
| Route | passthrough, **frame compositing with depth** (SkyCraft's route), falling back to a host-side mesh injection only for the viewmodel |
| Host | Skyrim SE **1.6.1170**, SKSE64 2.2.6, plugin built against **CommonLibSSE-NG v10.1.0** |
| Guest | **Xash3D FWGS** (built from source, MSVC 14.52, 32-bit) running **CS 1.6** assets |
| Guest client | `FWGS/cs16-client` (built from source, engine-version gate removed) |
| Transport | shared memory `Local\CJBRIDGE_v1`, seqlock per channel |
| Same route, prior art | `chasmlol/SkyCraft` (Minecraft inside Skyrim, open source), `reveriesyt/Skyfall` (FO4 inside Skyrim, closed) |

## 2. Ownership table

| System | Owner | Hand-back rule |
|---|---|---|
| Player camera | **Skyrim** | always; the guest never moves the player, it is told where to look |
| Player movement/physics | Skyrim | never handed to the guest in this build |
| Guest world geometry | Xash3D | guest renders it into its own frame; host only shows the picture |
| Collision in Skyrim | Skyrim | not bridged yet |
| NPCs / combat / inventory / saves | Skyrim | untouched |
| Guest HUD (health, ammo, crosshair) | Xash3D | rendered into the guest's GUI layer; may be hidden by config |
| Guest viewmodel (hands + gun) | **Xash3D** (current) / Skyrim mesh (planned) | see §7 |
| Menus, loading, pause | Skyrim | host stops compositing while a blocking menu is open |

## 3. Units and axes

Guest is GoldSrc: **1 unit = 1 inch**, Z up, X forward / Y left.
Host is Skyrim: **1 unit = 1.4285 cm** (70 units ≈ 1 m), Z up.

```
ratio = 1.78  (chosen: 72 GoldSrc units tall player ≈ 128 Skyrim units)   (measured)
sky.x =  gs.x * ratio      sky.y = -gs.y * ratio      sky.z =  gs.z * ratio
```

Camera, the only direction currently wired:

```
guest receives: camPos[3], three basis rows (forward, right, up), fovX
guest derives:  yaw   = atan2(forward.y, forward.x)
                pitch = asin(-forward.z)
host supplies:  RE::PlayerCharacter::Get3D()->world  (cameraRoot->world reads back as identity
                on 1.6.1170, so it is not usable)
```

Depth: guest exports normalised GL depth; host must **linearise** before comparing
(`z = near*far / (far - d*(far-near))`), because raw window depth sits at 0.99–1.00 for a
third-person view *(measured)*.

## 4. Channels

| Channel | Kind | Direction | Rate | When full/late |
|---|---|---|---|---|
| camera | snapshot, seqlock (odd while writing) | host → guest | 60 Hz | guest keeps the last good snapshot |
| frame | image, seqlock | guest → host | every guest frame | host shows the last frame, never blocks the guest |
| (planned) world/actor state | snapshot | host → guest | TBD | TBD |

Frame image is **640×360 RGBA + float depth** today *(measured: ~2 MB per frame)*. SkyCraft's
approach — shared GPU textures per layer — is the target; CPU readback is the current stand-in.

## 5. Protocol identity

```
name    Local\CJBRIDGE_v1
magic   0x4A42434A  ('CJBC')
version 1
order   little endian, 4-byte packing
restart the camSeq/frameSeq counters restarting at 0 means the other side restarted;
        the reader treats seq going backwards as "re-read everything"
```

## 6. Lifecycle

| Event | Behaviour |
|---|---|
| start order | guest first or host first, both fine: every side opens the mapping with `CreateFileMapping` and tolerates its absence |
| host without guest | host publishes camera, composites nothing, logs once |
| guest without host | guest renders with its own camera (no override) |
| loading / main menu | host stops compositing (`Loading Menu` / `Main Menu` open, or player 3D not loaded) |
| crash | mapping dies with the process; the other side sees `magic` unchanged but seq frozen and stops reading |
| uninstall | delete the plugin DLL, the ini and `CjBridge\`; the guest folder is independent |

## 7. Not covered (and what the player sees)

- **No gameplay bridging.** Shooting in Skyrim does not fire the guest's weapon; the guest is a
  camera-driven renderer here.
- **Guest HUD** is drawn by the guest unless disabled; Skyrim's own HUD is preserved because the
  composite happens at the interface-start hook, before Skyrim draws its UI.
- **Viewmodel**: currently a pixel layer. The mesh-injection attempt (AhShitRim's pipeline, ported
  line for line) is parked at `[Viewmodel] Enable=0` because the shape build crashes the game; see
  `MODLOG.md`.
- **Depth compositing** is not wired yet: the guest exports depth, the host does not consume it, so
  guest geometry is not occluded by Skyrim geometry.

## Checkpoints (how we know a change works)

| Slice | Proof |
|---|---|
| camera sync | guest view follows Skyrim's camera when turning *(passed)* |
| frame transport | `[20:26] composited N frames` with the guest counter rising *(passed)* |
| UI preserved | Skyrim HUD visible above the guest picture *(passed, with InsetPercent=0 the composite is off)* |
| depth | a Skyrim wall in front of the guest picture hides it, per pixel *(not started)* |
| viewmodel | CS hands and gun visible in Skyrim's first-person view *(not started)* |

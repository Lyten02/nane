# Rendering and environment

## Startup camera and lighting

A scene uses the `nane_scene` format. Choose a startup camera when saving a level. The editor and standalone runtime can load the scene's camera, lighting, tone mapper, fog and exposure. Use `diagnostic_hud: false` in the scene to hide the AA label during capture. Explicit CLI settings can override scene defaults.

A startup camera looks along its transformed local −Z axis. With no parent or roll, positive X rotation pitches up, Y = 0 looks along −Z and Y = 90° looks along −X. The fly camera preserves world +Y and clamps pitch to ±89°. Moving in the viewport leaves the authored camera transform intact. An explicit `--camera-z` selects the diagnostic camera.

Time of day is expressed in hours, world lengths in meters and day length in real seconds. The dynamic lighting path supports cascaded sun shadows and voxel GI. Use `--day-cycle off` to hold the sun still for lighting work. `--shadow-resolution` sets the side of the entire atlas to 1024, 2048, 4096 or 8192. Check support on the target device.

```bat
scripts\run_windows.cmd --lighting dynamic --gi voxel --day-length 600
scripts\run_windows.cmd --lighting-room --time-of-day 12 --day-cycle off --camera-z 4 --gi-extent 48
```

Fog uses scene fields `color`, `density`, `height_falloff`, `base_height`, `start_distance`, `maximum_distance` and `maximum_opacity`. Use fixed exposure for repeatable screenshots. Emissive materials accept linear HDR RGB factors and an optional sRGB texture. [Emission and scene exposure](MATERIAL_EMISSION.md)

## Anti-aliasing and motion blur

In the runtime, **F6** cycles supported methods and **F7/F8** adjust quality. Select `--aa off`, `smaa`, `msaa2x`, `msaa4x` or `fsr3` at launch. SMAA supports spatial `--smaa-mode 1x` and temporal `t2x`. Example settings are `--aa smaa --smaa-mode t2x --smaa-quality ultra` or `--aa fsr3 --fsr-quality quality`. Inspect `debug.get_capabilities` for available sample counts, resolve policy and temporal support.

The MCP command `render.set_motion_blur` accepts mode, quality, shutter, angle, maximum radius and fade range. Modes are off, camera, objects and all. Quality selects 8 or 16 taps. Set the angle from 0–360° and the radius from 1–64 px. Two zero fade distances disable camera fade. Blur supports AA Off, SMAA 1x and FSR Native. Check requested and actual settings in the returned state.

## Weather and water

Open **Window → Weather**. **Enable cloud layer** controls cloud visibility. **Preview weather in Edit** advances the wind and weather simulation. Switching it off freezes the visible clouds and shadows at their current position. Changing parameters still updates the view. Save the scene to author weather for Play and the standalone game. Play starts at the authored initial phase. Pause holds it. Stop restores the editor snapshot. The day clock is independent.

| Control | Effect |
| --- | --- |
| Coverage and Density | Fraction of sky and optical thickness. Try coverage 1 and density 2 for overcast. |
| Initial cloud gradient and Gradient heading | Contrast between the cloudy and clear sides, and the direction toward clear sky. 0° is +X and 90° is +Z. |
| Start offset and Center start at camera | Distance of the front from the origin along its heading. The button places it over the camera. |
| Gradient width and Edge blending | Width in meters and softness within that width. Edge blending defaults to 75%. |
| Base altitude and Layer thickness | Vertical position and depth in meters. The camera can enter the layer. |
| Varied formations and Variation range | Fraction of formations with individual variation and the maximum variation in size and density. |
| Wind heading and Wind speed | Motion along the heading in m/s. A speed of zero holds the clouds still. |
| Shadow strength and Transition | Attenuation of direct sunlight and time in seconds to reach the target settings. |

For a half-cloudy sky, raise the initial gradient, place its center at the camera and orient the heading toward clear sky. Set wind and preview the front crossing the camera. Use **Rain enabled** or the **Drizzle** and **Downpour** presets for precipitation. Intensity changes droplet count, rain haze and sound. Set fall speed, splashes and volume separately. A solid box collider following a roof shelters the area beneath it. The runtime accounts for up to eight nearby shelters and dries wet surfaces over time.

**Rain buildup** thickens, darkens and lowers storm clouds. **Storm enabled in scene** saves automatic lightning. **Start simulation** and **Stop simulation** audition the effect. Set discharge interval (2–120 s), flash strength, thunder volume and duration. Thunder uses the SFX bus and travels from the discharge at 343 m/s. [Thunder credits](../LICENSES/thunder.txt) · [Rain credits](../LICENSES/rain.txt)

An ocean node stores its surface settings. Scene weather stores the sea state. Adjust calm and storm appearance, waves, foam and sound in the water controls. Local lakes, rivers and streams can coexist with the ocean. Set `ocean.shore_reflections` (0–1) to blend in screen-space reflections of visible shores and objects.

The editor and game accept partial `weather.set` updates. To bring in a storm over eight seconds, send the following arguments.

```json
{"sea_state":1,"transition_seconds":8,"ocean":{"foam":0.9,"sound_volume":0.8},"rain":{"enabled":true,"intensity":1,"fall_speed":12,"splashes":1,"volume":0.8}}
```

Read `weather.get` for targets, current cloud and sea state, current rain and surface wetness. Native modules can update `SceneDocument::weather`.

## Particles

Choose **Scene → Add particle emitter**, then **Inspector → VFX emitter → Apply preset**. Fire uses elongated additive sprites. Smoke uses spread, turbulence and an end-radius multiplier. Lightning follows local +Y and supports length, jitter, branching and flash interval. Use the node transform for direction and world meters for size. A fire and a smoke emitter grouped under a common parent can be saved as a prefab.

A game module may call `GameplayUpdateContext::emit_particle_burst` once per event. The call copies settings and world transform, returns success, and releases the effect after its lifetime. The runtime supports 64 simultaneous GPU bursts in addition to 256 visible scene VFX nodes. To preview the presets, run `nane.exe --render-fixture particle-gallery --no-audio`.

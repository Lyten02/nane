# Cooked character morphs

A skinned model can reference a sidecar using `"morphs": "face.nanemorph"`. Set `generate_lods` to false and preserve the original vertex order. This path expects fixed topology and no separate LOD meshes or impostors. Keep affected vertices first. Unaffected submeshes such as hair and apparel can follow them without consuming target storage.

## NMR1 layout

Every field is little-endian. The loader bounds the sidecar to 96 MiB or the mesh-file budget, whichever is smaller. The complete skin buffer must also fit the device storage-buffer limit.

| Offset in bytes | Stored value |
| --- | --- |
| 0 | ASCII `NMR1` |
| 4 | uint32 count V of affected vertices, starting at vertex zero |
| 8 | uint32 count T of targets |
| 12 | uint32 index of the first of T contiguous palette controls |
| 16 | T blocks of V records, each record comprising six finite IEEE binary16 values |

A record stores position delta XYZ in model units, followed by normal delta XYZ. The payload size is exactly `12 * V * T` bytes. A control is a separate skeleton root named with the prefix `morph:` and an identity bind transform. Keep these controls out of the physical skin weights. Set a control's local X translation to the signed scalar coefficient using a normal animation translation track. Use zero for the rest pose. This representation allows the usual animation sampler and instance palette to carry the weights.

Call `compute_skinning_matrices` after sampling a clip. Submit its active matrices through `set_skinned_model_pose`. In the Vulkan skinning pass, the shader accumulates all weighted bind-space position and normal deltas before applying skeletal transforms. The original tangents follow the skeleton. The material maps stay static.

`load_model_with_morphs` returns the sidecar separately for GPU preparation. The ordinary cooked loader validates the same references and discards the extra payload. The renderer uses the original vertex order, appends the sidecar to the skin stream and sets the offset in words. A zero offset selects ordinary skinning. Include the sidecar when packaging the model.

`nane_renderer_skinning_tests` checks malformed data and renders two independent instances with opposite target coefficients. The test checks pixel regions above and below the projected neutral patch.

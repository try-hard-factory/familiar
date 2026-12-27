# 3D canvas prototype

This branch adds `.glb`, `.gltf`, and `.obj` models as canvas items. Build with
Qt 6 including Quick Widgets and Quick 3D. In Familiar, choose
**Insert → 3D model...**, drag a local model onto the canvas, or paste a copied
model file. Use a self-contained GLB 2.0 for binary models.

For `.gltf`, keep its referenced buffers and images beside it. For `.obj`, keep
its `.mtl` and diffuse textures (`map_Kd`) beside it. Files in subfolders are
also supported. Imported resources are packed into a GLB, so the saved board
does not depend on the source files.
The OBJ importer looks for missing texture maps directly beside the OBJ,
in its `textures` subfolder and in a sibling `textures` folder. It matches
the whole material name followed by a map suffix, ignoring punctuation and
case. For example, `Upper_Part_BaseColor.png` matches `Upper_Part`. It
recognizes base color, normal, roughness, metallic, occlusion, and emissive
maps. Simple concave faces are triangulated during import.

Models dropped together are prepared one at a time. Cancel discards the
entire pending batch. Valid models are inserted together in one undo step,
and Familiar reports any files it could not import.

The initial preview is rendered by the same 3D viewer used after unlocking, in a
separate process so large models do not freeze the canvas. If that renderer is
unavailable, a simpler software preview is used. When available on PATH,
Qt Quick 3D's optional `balsam` tool converts the GLB to a temporary QML
scene. Otherwise Qt's RuntimeLoader opens the GLB directly.

The imported item is selected and transformed like a picture. Select it and
press the padlock button below it to unlock 3D rotation; double-clicking the
model is a shortcut. Inside a locked group, the first double-click selects
the model and the next opens it. Drag inside its frame to rotate and use the wheel to
change the camera distance. Press the padlock again or **Esc** to return to
the canvas. The camera change is undoable.

The `.fml` contains the imported GLB, camera angles and distance, and a
preview image. Scene export uses the preview. The viewer creates a temporary
file while the item is alive because Qt's runtime loader reads from a URL.

This is a trial implementation. Live 3D controls use an axis-aligned widget,
so a model item with a 2D rotation or crop can have a mismatched editing frame.
The model preview is captured from the Qt Quick widget when editing ends; a
graphics backend that cannot capture a framebuffer keeps the previous preview.
Older Familiar versions do not understand the `model` item type.

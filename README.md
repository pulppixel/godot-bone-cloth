# Bone Cloth

Bone-based cloth for Godot 4.7: hair, skirts, capes, tails and breasts that sway with the character.

<p>
<img width="99%" alt="Long hair parting over the shoulders on landing" src="media/hero.gif" /><br>
<img width="33%" alt="A skirt swinging as she stops" src="media/skirt.gif" /><img width="33%" alt="A tail whipping through a vault" src="media/tail_vault.gif" /><img width="33%" alt="Hair flowing over the shoulders" src="media/collision.gif" />
</p>

- Sphere, capsule, box and plane collisions keep cloth out of the body, and skirts can cling to the thighs (`collision_friction`).
- Chains can be linked for skirts and capes, skirts keep their round shape (`link_bending`), and long hair can part over the shoulders.
- A mesh mode moves skirts and coats that have no bones of their own: paint the mesh in the editor.
- A `BoneClothWind3D` node blows hair and clothes, and keeps them moving while the character stands still.
- Hair and skirts flare out when the character spins (`centrifugal_acceleration`).
- Cloth rides moving platforms without being thrown about (`anchor`).
- Limits for wild moves: a max distance and a backstop, hinge and one-way bends, and a tether against folding.
- Its own tick rate per node, culling by camera and distance, and a smooth start after a teleport or reset.
- Ten presets to start from, editor gizmos, and docs in the editor (F1).

## Videos

<a href="https://youtu.be/B8XE65gJaQk"><img width="33%" alt="Tutorial video on YouTube" src="https://img.youtube.com/vi/B8XE65gJaQk/maxresdefault.jpg" /></a><a href="https://youtu.be/nMj-gu3MNsc"><img width="33%" alt="Wind video on YouTube" src="https://img.youtube.com/vi/nMj-gu3MNsc/maxresdefault.jpg" /></a><a href="https://youtu.be/wyOHvZir-po"><img width="33%" alt="Centrifugal video on YouTube" src="https://img.youtube.com/vi/wyOHvZir-po/maxresdefault.jpg" /></a>

## Install

Get it from the [Godot Asset Store](https://store.godotengine.org/asset/pulppixel/bone-cloth/), or download the zip from
[Releases](https://github.com/pulppixel/godot-bone-cloth/releases) and extract it into your project.
It runs on Windows, Linux and macOS.

<details>
<summary>Build it yourself</summary>

```
git clone --recursive https://github.com/pulppixel/godot-bone-cloth.git
cd godot-bone-cloth
scons target=template_debug
scons target=template_release
```

Then copy `project/addons/bone_cloth` into your project's `addons/`.

</details>

## Use

1. Add a `BoneClothSimulator3D` under a `Skeleton3D`.
2. Add a chain and set its root and end bones.
3. Pick a preset from the node's toolbar menu.
4. Add collisions under the simulator and set their bones.

For a skirt or coat with no bones along the cloth, use the mesh mode instead of chains:

1. Add a `BoneClothSimulator3D` under a `Skeleton3D` and set its `mesh_instance` to the clothed mesh.
2. Paint in the 3D view with the toolbar: Move on the cloth that swings, Fixed on a band along the waist.
3. Add collisions and sync bones as for chains.

Fill paints the whole mesh at once. With Through on, the brush also paints the back and the parts behind, so one stroke goes all round the waist. Layered clothes, such as an apron over a skirt, are not supported yet.
When the rig has bones along the cloth, as VRoid skirts do, chains work better.

For wind, add a `BoneClothWind3D` anywhere in the scene and rotate it to aim. It blows along its -Z axis.

To try the demo, open `project/` in Godot 4.7 and run it.

## Credits

The solver and the sphere and capsule collisions are ported from [KawaiiPhysics](https://github.com/pafuhana1213/KawaiiPhysics).
The demo characters are [VRoid Studio](https://vroid.com/en/studio) sample models.
The demo hover board is [XYZ Daily. Day 4. Hoverboard](https://sketchfab.com/3d-models/xyz-daily-day-4-hoverboard-e34bc891297145f181a66595b478e55b) by Olyona Kuznetsova.

## License

MIT. Third-party licenses are in `THIRD_PARTY_NOTICES.md`.

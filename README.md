# Easy Multi Save Addons

**Current Version: 1.4.7**

**Easy Multi Save Addons** adds autosaves, checkpoints, and support for streamed actors and other gameplay state to Easy Multi Save (EMS). Pick an addon below and follow its quick start.

## Addons

| Addon | Use it for | Start with |
| --- | --- | --- |
| [Autosave and Checkpoints](Docs/AUTOSAVE_CHECKPOINTS.md) | Autosaves, player-named saves, save menus, and checkpoints. | Call **Request Autosave** or **Manual Save**, or place an **EMS Checkpoint**. |
| [Actor Spawner](Docs/ACTOR_SPAWNER.md) | Runtime actors that belong to one streamed level or World Partition cell. | Place an **EMS Actor Spawner** there and call **Spawn Actor**. |
| [World Partition Placed Actors](Docs/WORLD_PARTITION_PLACED_ACTORS.md) | Placed actors that move around a World Partition map. | Add an **EMS World Partition Placed Component** to the placed actor. |
| [World Partition Runtime Actors](Docs/WORLD_PARTITION_RUNTIME_ACTORS.md) | Spawned actors that move around a World Partition map. | Call **Spawn World Partition Runtime Actor**. |
| [Geometry Collection](Docs/GEOMETRY_COLLECTION.md) | Fractured Chaos Geometry Collections. | Use an **EMS Geometry Collection Actor**. |
| [Level Sequence](Docs/LEVEL_SEQUENCE.md) | Level Sequence playback position and state. | Use an **EMS Level Sequence Actor**. |
| [Instanced Meshes and Foliage](Docs/INSTANCED_MESHES_AND_FOLIAGE.md) | Removed, moved, or replaced ISM/HISM instances and painted foliage. | Place one **EMS Instance Manager** in the persistent level. |
| [Physics Streaming Guard](Docs/PHYSICS_STREAMING_GUARD.md) | Stopping players, characters and physics actors from falling through ground that hasn't streamed in. | Automatic for supported player pawns and AI characters. Add an **EMS Physics Streaming Guard** component to other physics actors. |

**Physics Streaming Guard** is a gameplay safeguard; it does not save anything itself.

## Requirements

- Unreal Engine 5.8
- Easy Multi Save **1.87** or newer, built for Unreal Engine 5.8.
- Unreal's **Geometry Collection** plugin (enabled automatically)

## Installation

1. Copy both plugin folders into your project's `Plugins` folder:

   ```text
   <Project>/Plugins/EasyMultiSave/
   <Project>/Plugins/EmsAddons/
   ```

2. In **Edit → Plugins**, enable **Easy Multi Save** and **Easy Multi Save Addons**, then restart the editor if asked.

For the example project, install your licensed copy of EMS in `Plugins/EasyMultiSave/` and open `EMSAddonsDev.uproject`. Build the editor target if Unreal asks for missing modules.

## Version history

See the [changelog](Plugins/EmsAddons/CHANGELOG.md) for release history. The guides describe the current source, including fixes listed under **Unreleased**. Projects upgrading their autosave setup from 1.4.3 can follow the [upgrade notes](Docs/AUTOSAVE_CHECKPOINTS.md#upgrading-from-143).

## License

EMSAddons is source-available under the [EMSAddons License](Plugins/EmsAddons/LICENSE). Use requires authorization under a valid Easy Multi Save license, and EMS must remain a required dependency. Compiled EMSAddons code may be shipped as part of packaged games and applications. Standalone use or redistribution as a standalone product is not permitted.

Use of EMSAddons requires a valid Easy Multi Save license, including licenses obtained through Fab or the legacy Unreal Engine Marketplace, and successful verification of the applicable license entitlement through the official Easy Multi Save support Discord or another verification method designated by the copyright holder.

Easy Multi Save, Unreal Engine, and template content remain subject to their own licenses.

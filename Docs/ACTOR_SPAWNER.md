# Actor Spawner

Use **EMS Actor Spawner** for runtime actors that belong to one streamed level or World Partition cell. The actors stream out and back in with the spawner. For actors that should follow their *current* location instead, use [World Partition Runtime Actors](WORLD_PARTITION_RUNTIME_ACTORS.md).

## Quick start

1. Place an **EMS Actor Spawner** in the level or cell that should own the actors.
2. Call **Spawn Actor** on it. Keep the returned ID if you need to find the actor later.
3. Call **Destroy Spawned Actor** to remove one permanently.
4. Save and load with **Level** enabled on the EMS nodes.

Spawned actors don't need the EMS Actor Save Interface; the spawner saves and restores them.

## Good to know

- **Spawn Actor** can return an empty actor while EMS is about to load saved level data automatically at World Partition startup, during an EMS Level save or load, or while EMS loads the spawner's streamed level. You can spawn from the spawner's own restore events, including **On Restore Finished**.
- Fresh spawns keep transform changes made in **Begin Play**, such as snapping to the ground.
- Restored actors get the normal EMS load callbacks. Saved Blueprint structs on the actor and its EMS save components follow the **Auto Save Structs** setting.
- Saved attachment to the spawner is restored. For a record without a saved spawner attachment, an attachment to another actor set in **Actor Loaded** is kept. Use **On Actor Restored** to rebuild other links after the spawner applies its saved attachments.
- Duplicating a spawner in the editor gives the copy a new identity. Moving it to another level keeps its identity.
- Gameplay copies that carry a spawned actor's tags receive their own saved identity when the spawner next saves or loads. Once adopted, they appear in **Get All Spawned Actors** and can be removed with **Destroy Spawned Actor**. **On Actor Spawned** fires for actors created with **Spawn Actor**.
- Spawning, removal, and restoration run on the server or in standalone. Replication is your project's responsibility.

## Blueprint nodes

Call these on **EMS Actor Spawner**.

| Task | Nodes |
| --- | --- |
| Spawn or remove | **Spawn Actor**, **Destroy Spawned Actor** |
| Find actors | **Get Spawned Actor**, **Get All Spawned Actors**, **Get Spawned Actor Id** |
| Check ownership | **Was Spawned By This**, **Has Spawned Actor Record** |
| Check restoration | **Has Finished Restoring**, **Get Last Restore Result** |
| Read the spawner's ID | **Get Spawner Identity** |

## Events

| Event | Meaning |
| --- | --- |
| **On Actor Spawned** | **Spawn Actor** created an actor. |
| **On Actor Removed** | A spawned actor was destroyed during gameplay. |
| **On Restore Started** | The spawner began restoring its saved actors. |
| **On Actor Restored** | One actor was restored. Rebuild links between actors here. |
| **On Restore Finished** | Restoration ended. Check the result for failed or skipped actors. |

Some actors finish restoring later, such as an **EMS Level Sequence Actor** or **EMS Geometry Collection Actor**. If that matters, check them with **Is EMS Addon Restore Complete**.

## Settings

| Setting | Default | Purpose |
| --- | --- | --- |
| **Max Spawned Actors** | 1,024 | How many actors this spawner manages. |

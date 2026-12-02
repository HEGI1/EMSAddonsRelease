# World Partition Runtime Actors

Use **Spawn World Partition Runtime Actor** for spawned actors that move around a World Partition map, such as player-built structures or wandering NPCs. They unload when their current area streams out and return, with their saved state, when it streams back in.

## Quick start

1. Add the **EMS Actor Save Interface** to the actor class.
2. Call **Spawn World Partition Runtime Actor** at a location inside a loaded cell.
3. Save and load with **Level** enabled on the EMS nodes. For automatic cell persistence, use the [streaming settings below](#multiple-maps-and-older-saves).

The addon creates its own manager. A spawn can return an empty actor while its destination cell is loading, while EMS is about to load saved level data automatically at startup, or during an EMS Level save or load. Player-only EMS operations and loads for unrelated cells can run while you spawn an actor.

## Good to know

- Actors move freely between cells. Their current position decides when they unload. On a 2D Spatial Hash, cell coverage uses X and Y, including for actors above the cell's authored geometry.
- A character or physics actor also unloads when the floor under it streams out.
- Destroying an actor during gameplay or in its own **Actor Loaded** callback removes its saved record. Loading an earlier save brings it back if it was alive then.
- Link actors with **soft references** or saved IDs so you can resolve them after recreation. Saved Blueprint structs follow the EMS **Auto Save Structs** setting.
- **NPCs:** set **Auto Possess AI** to **Spawned** or **Placed in World or Spawned** so restored Pawns get an AI Controller. Restart AI behavior in **Actor Loaded**.
- In **End Play**, use **Is Managed Actor Removal In Progress** to tell streaming removal apart from gameplay destruction.
- Up to 4,096 actors per map. HLOD and Runtime Data Layers aren't supported.
- Saving and restoration run on the server or in standalone. Replication is your project's responsibility.

## Multiple maps and older saves

For automatic EMS cell saving and loading, enable **Streaming Saving** and set **Multi-Level Saving** to **Streaming** for one map or **Full** for multiple maps. **Basic** can keep the registries for multiple persistent maps. Use **Full** when those maps also need automatic cell saving and loading.

Use EMS **Runtime Classes** redirects if you rename a saved actor class.

**Saves from before 1.3.0** are not restored for these actors, and a warning is logged. Save again to write data in the new format.

## Which addon?

- Actor should stream with its **current position** → this addon.
- Actor should belong to **one specific level or cell** → [Actor Spawner](ACTOR_SPAWNER.md).
- Actor is **placed in the editor** → [World Partition Placed Actors](WORLD_PARTITION_PLACED_ACTORS.md).

## Blueprint nodes

These are library nodes; no subsystem reference is needed.

| Task | Nodes |
| --- | --- |
| Spawn an actor | **Spawn World Partition Runtime Actor** |
| List loaded actors | **Get World Partition Runtime Actors** |
| Check an actor | **Is World Partition Runtime Actor Managed**, **Is Managed Actor Removal In Progress** |
| Count loaded and unloaded actors | **Get Managed Runtime Actor Count**, **Get Dormant Runtime Actor Count** |

Classes with an **EMS World Partition Placed Component** can't be spawned this way.

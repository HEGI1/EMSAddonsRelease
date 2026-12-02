# World Partition Placed Actors

Use **EMS World Partition Placed Component** for actors placed in the editor that move around a World Partition map, such as vehicles or pushable objects. They unload when their current area streams out and return, with their saved state, when it streams back in.

## Quick start

1. Add the **EMS Actor Save Interface** to the actor class.
2. Place the actor in the **main** World Partition map.
3. Add one **EMS World Partition Placed Component** to the class or the placed actor in the editor.
4. Save the map. Keep **Level** enabled on the EMS save and load nodes. For automatic cell persistence, use the [streaming settings below](#multiple-maps-and-older-saves).

Leave **Is Spatially Loaded** off. The component sets it automatically when you author the actor in the editor.

## Good to know

- Actors move freely between cells and keep their identity across streaming and loads. **Get Placement Id** is available during **Begin Play** on recreated actors, including actors with a Blueprint-authored marker.
- A character or physics actor also unloads when the floor under it streams out.
- When EMS is configured to load saved level data automatically at startup, the addon waits for that load before reconciling placed actors.
- Destroying an actor during gameplay or in its own **Actor Loaded** callback records its destruction. Loading an earlier save brings it back if it was alive then.
- Link actors with **soft references** or saved IDs. Hard references and attachments aren't reconnected after recreation.
- Mark per-instance values for EMS saving. Put components the actor needs after recreation on its class. Saved Blueprint structs follow the EMS **Auto Save Structs** setting.
- A recreated placed Pawn with **Auto Possess AI** set to **Placed in World** gets its default AI controller if it still lacks one.
- Add an [EMS Physics Streaming Guard](PHYSICS_STREAMING_GUARD.md) in the actor's class if it needs one after recreation.
- In **End Play**, use **Is Managed Actor Removal In Progress** to tell streaming removal apart from gameplay destruction.
- The editor-placed state is read before **Begin Play**, so the actor's **Actor Pre Save** and **Actor Saved** events run once early. Check **Is Capturing Authored Defaults** in those events to skip anything that needs Begin Play.
- Up to 4,096 placed actors per map, including destroyed ones.
- Restoration runs on the server or in standalone. Replication is your project's responsibility.

**Not supported:** actors in Level Instances, conventional streamed sublevels, Runtime Data Layers, or HLODs.

## Multiple maps and older saves

For automatic EMS cell saving and loading, enable **Streaming Saving** and set **Multi-Level Saving** to **Streaming** for one map or **Full** for multiple maps. **Basic** can keep the registries for multiple persistent maps. Use **Full** when those maps also need automatic cell saving and loading.

Use EMS **Runtime Classes** redirects if you rename a saved actor class.

**Saves from before 1.3.0** don't restore these actors: they return to their editor-placed state, including ones the player destroyed, and a warning is logged. Save again to write data in the new format. A save with no data for an actor also uses its editor-placed state.

## Blueprint nodes

Use **Get World Subsystem** → **EMS World Partition Placed Subsystem** for the subsystem queries. **Is Managed Actor Removal In Progress** is a Blueprint library node (callable directly from the actor's **End Play**), and **Get Placement Id** is on the component.

| Task | Nodes |
| --- | --- |
| Check an actor | **Is Placed Actor Managed**, **Is Capturing Authored Defaults** (subsystem); **Is Managed Actor Removal In Progress** (Blueprint library) |
| List loaded actors | **Get Managed Placed Actors** |
| Read the actor's saved ID | **Get Placement Id** |

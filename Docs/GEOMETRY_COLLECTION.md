# Geometry Collection

Use **EMS Geometry Collection Actor** to save which pieces of a Chaos Geometry Collection have broken off and where they are.

## Quick start

1. Place an **EMS Geometry Collection Actor** instead of the standard Geometry Collection Actor.
2. Assign its Geometry Collection asset and set up Chaos as usual.
3. Save and load with **Level** enabled on the EMS nodes.

It works in streamed levels and World Partition, and already includes a [Physics Streaming Guard](PHYSICS_STREAMING_GUARD.md).

## Good to know

- Fracture state and piece positions are saved. Pieces still held together by an internal Chaos cluster stay bonded when restored. Chaos removal and decay timers are not saved.
- By default, a save only restores onto the same Geometry Collection asset. See **Asset Mismatch Policy** below.
- Chaos may need time to initialize before restore can finish. Check **Get EMS Addon Restore Result** if restore fails. The saved fracture state is kept for a later restore. The restored piece state seeds the new Chaos physics proxy. If the proxy fails to become ready after the restore has applied piece state, the actor disables simulation.
- Saving and restoration run on the server or in standalone. Replication is your project's responsibility.

## Blueprint nodes

| Task | Nodes |
| --- | --- |
| Check whether restoration finished, and how | **Is EMS Addon Restore Complete**, **Get EMS Addon Restore Result** |

Use the actor as **Target** and read the result to check for success.

## Settings

| Setting | Default | Purpose |
| --- | --- | --- |
| **Asset Mismatch Policy** | Reject | **Reject** restores only onto the saved asset. **Allow If Hierarchy Matches** also accepts a different asset with the same hierarchy and authored transforms. |

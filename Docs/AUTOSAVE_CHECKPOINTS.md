# Autosave and Checkpoints

Add autosaves, named saves, and checkpoints to an EMS project. Each successful addon save becomes the current EMS slot. Use **Load Save** for a Continue button that opens the saved map and restores it.

## Quick start

Get **EMS Autosave Subsystem** with **Get Game Instance Subsystem**.

| To… | Do this |
| --- | --- |
| Autosave at a milestone | Call **Request Autosave**. |
| Let the player name a save | Call **Manual Save** with a **Save Name**. |
| Add a checkpoint | Place an **EMS Checkpoint** and resize its **Trigger**. It activates when the player walks in. |
| Return to the last checkpoint | Call **Load Last Checkpoint**. |

[Add your menu and loading maps to Excluded Maps](#menu-and-loading-maps). Call **Set Current Save Slot** when the player starts or selects a playthrough. Setting it on **Begin Play** can override the slot that **Load Save** selected. If your game calls EMS **Load Game Actors** on **Begin Play**, skip it while **Is Save Load In Progress** or **Is Checkpoint Load In Progress** is `true`.

Enable timed or post-map-load autosaves in [Settings](#settings) when you need them.

## Checkpoints

1. Place an **EMS Checkpoint** in a gameplay map.
2. Resize its **Trigger**. The trigger's center is where the player respawns.
3. The checkpoint activates when the player enters it, or when you call **Activate Checkpoint**.
4. Call **Load Last Checkpoint** to return. It opens the checkpoint's map if needed. After EMS loads the save, the addon places the player at the trigger center and keeps the pawn's rotation. Placement waits for the checkpoint actor if its cell is still streaming in.

Use **Has Checkpoint** to decide whether to offer the action. Handle a `false` return from **Load Last Checkpoint**, which also checks the save archives and whether a load can start.

**On Checkpoint Activated** means the request was accepted. A checkpoint can wait for World Partition startup. While it waits for its save, **Is Activation Pending** is true. **Was Activated This Session** becomes true when the checkpoint's own save starts and returns to its earlier value if the save fails. Use **On Checkpoint Committed** to confirm the write.

**Trigger Once** is on by default. Keep **Level** enabled in **Save Data Flags** to save the actor's activation state. Call **Reset Checkpoint** to let it fire again.

By default, checkpoints in a playthrough share one slot. Give checkpoints different **Checkpoint Slot Names** to keep separate snapshots. Names EMS cannot store and reserved backup names use the shared slot. Later autosaves and manual saves keep a reference to the current checkpoint.

After a checkpoint slot is overwritten, older saves stop offering **Load Last Checkpoint** for their previous snapshot. The checkpoint slot must have a valid primary checkpoint record. A backup of that record may describe an older activation than the current Player and Level data.

Checkpoint IDs are assigned automatically. Use **Regenerate Checkpoint ID** only to fix a duplicate; changing an ID breaks references in existing saves.

## Autosaves

Call **Request Autosave** at milestones such as finishing an objective. A return value of `true` means the request was accepted. Requests wait for blockers, the **Minimum Time Between Saves**, and streaming, including World Partition startup. Several requests can combine into one save. Use **On Autosave Completed** to confirm the write.

**Automatic Saves Require Loaded Progress** is on by default. For existing saves, it holds **Periodic Autosave** and **Autosave After Map Load** until this session loads progress or writes a save for that EMS user and profile. To resume from an existing save, load its Player data if your addon settings include Player and the slot has it. After World Partition's automatic startup Level load, use Continue to resume existing progress. The map-load trigger skips the save after waiting up to 10 seconds for progress. The periodic timer checks again on each interval.

The guard applies to those two triggers. **Request Autosave**, **Manual Save**, and checkpoints can still save the current progress.

### Keep several autosaves

**Autosave Slot Count** controls how many autosaves are kept:

| Count | Behavior |
| --- | --- |
| `0` (default) | Overwrite the profile's main slot. |
| `1` | Overwrite one dedicated autosave slot. |
| `2`–`10` | Rotate through that many slots, keeping the current save available while writing the next one. |

Use `2` or more if you want a fallback when a save fails or the game crashes mid-save.

### Pause autosaving

Call **Add Autosave Blocker** with a name such as `Combat` or `Cutscene`, and **Remove Autosave Blocker** with the same name afterward. Saving resumes when the last blocker is removed. Blockers are cleared on map change, so add them again on the new map if needed.

## Manual saves

Call **Manual Save** with a **Save Name**. Saving again with the same name replaces that save. An optional **Display Name** sets the menu label.

Manual saves ignore **Enable Autosave**, blockers, and the minimum save interval. Handle a `false` return immediately. Common causes are an excluded map, a save or load already running, streaming still in progress, or a blank, invalid, or reserved backup name. See [Pause menus](#pause-menus) for saving from a paused game.

## Save and load menus

1. Call **Get Save Slots With Details** to list the current profile's saves, newest first.
2. Show each row's **Display Name**, **Save Type** (`Autosave`, `Manual`, or `Checkpoint`), and **Time Stamp**. Keep its **Slot Name** for loading.
3. Pass the **Slot Name** to **Load Save** and handle a `false` return immediately.
4. If accepted, finish the menu action on **On Save Loaded** or **On Save Load Failed**.

**Load Save** reopens the map even if the player is already there. Unsaved progress is lost. Save lists leave the current slot selection intact.

Use the slot name with EMS's **Get Named Save Slot** for level and player names, or **Import Save Thumbnail** for a thumbnail.

### Display names

Keep **Slot Name** as the save identifier. **Display Name** is a localizable label that preserves capitalization and spaces. Labels can repeat.

| Save type | Set the label with |
| --- | --- |
| Checkpoint | The checkpoint actor's **Display Name** |
| Autosave | **Set Autosave Display Name** (for example the current area), or **Request Autosave → Display Name** for one save |
| Manual | **Manual Save → Display Name**; empty uses the **Save Name** |

The default label for future autosaves is session-only and survives map travel. Use **Set Save Slot Display Name** to rename an existing save without changing its timestamp or EMS backup. Unlabeled saves use a name derived from the slot.

## Menu and loading maps

Add every non-gameplay map to **Excluded Maps** so an addon save cannot replace gameplay progress with a menu or loading map. **Load Save** and **Load Last Checkpoint** still work there. Gate your own direct EMS saves separately.

## Several games per player

A **profile** groups the saves of one playthrough. Without setup, everything uses the EMS default slot as one profile.

For separate games, call **Set Current Save Slot** with a profile name such as `Game1` when the player **starts or selects** a game. Save menus then list only that profile's saves. **Get Save Profile** returns the current profile.

## Upgrading from 1.4.3

- **Autosave When Leaving Map** was removed. If you need a save before travel, call **Request Autosave** before opening the next map and wait for **On Autosave Completed**.
- Use the load-in-progress checks for a custom EMS load on **Begin Play**. [Quick start](#quick-start)
- Pass primary slots to the addon load nodes. EMS can use eligible backup files when it opens a primary slot. [EMS backups](#ems-backups)
- A paused EMS streaming task needs gameplay to resume before it can finish. [Pause menus](#pause-menus)
- The `.ini` crash-recovery journal was removed. Use at least two rotating autosave slots to keep an earlier save available after an abrupt process exit. [Keep several autosaves](#keep-several-autosaves)
- If you still have a checkpoint record from 1.1, activate a checkpoint again to write a current record.

## Good to know

### Saving and loading through EMS

- After a checkpoint, the current slot is the checkpoint slot. A direct EMS **Save Game Actors** call would overwrite the checkpoint, so use **Request Autosave** or **Manual Save** for later progress.
- Loading saved progress cancels queued saves from the previous gameplay state.
- **Carried Custom Files** copies slot-bound EMS custom saves from the previous slot when an addon save switches slots. Enter each custom save's **File Name** without the `.sav` extension. Entries that resolve to the same name are copied once. Use **Get Custom Save Object** to fetch them in the current slot.
- Saving and loading run on the server or in standalone. Replication is your project's responsibility.
- **Load Save** and **Load Last Checkpoint** honor EMS **Level Redirects**, so saves and checkpoints created before a map rename travel to and load in the renamed map.

### World Partition and level streaming

For automatic streaming persistence, set EMS **Multi-Level Saving** to **Streaming** for one map or **Full** for multiple maps, and keep **Streaming Saving** enabled. Keep **Level** selected in the addon's **Save Data Flags** to save world state. When a save switches to an occupied slot in a streaming session, the addon clears that slot's old Level data so newly streamed cells use the running session's state. With EMS automatic backups enabled, the addon backs up the old Level file when the new save will write Level data.

### EMS backups

Enable **Auto Backup Previous Data** in EMS to keep previous files when a save overwrites a slot. Before loading, the addon checks the Slot, Player, and Level files EMS may read. It refuses unreadable archives that EMS cannot recover from a backup. A valid Player or Level archive with an incompatible **Multi-Level Saving** mode is also refused.

Use a regular EMS user and primary slots with the addon. EMS handles backup fallback for those slots. On desktop, backup slot names end in `_bak0`. **Set Save Slot Display Name** preserves existing EMS backups.

### Pause menus

**Manual Save** and **Load Save** can run from a pause menu. **Load Last Checkpoint** can run while paused when it opens another map. For a checkpoint on the current map, resume gameplay first. If the load is refused, any player placement already waiting for a checkpoint cell can still finish.

When a save starts while paused, **Is Autosave Active** stays true through pause restoration. After EMS restores pause, the addon fires **On Autosave Completed** or **On Autosave Failed**. A listener can then start a follow-up save.

If another EMS task or active streaming prevents a save or load from starting, let it finish and try again. Resume gameplay if the pause is keeping that task from finishing.

### Failed and interrupted saves

If an addon save fails or is interrupted by map travel or orderly shutdown, the addon rolls back changes to the target slot and its EMS backups. Existing Level and custom save files are preserved even if the target was already missing its `Slot.sav` metadata. The save list still requires `Slot.sav`. A failed first save is cleaned up, and the addon returns to the previous slot if the failed slot is still selected for that EMS user.

**Load Save** and **Load Last Checkpoint** return `false` while a rollback is pending for the selected user. A failed same-map checkpoint load or failed map open restores the previous slot if the load's save user and target slot are still current.

An abrupt process exit can interrupt a multi-file save before the addon's rollback runs. With at least two rotating autosave slots, a save targets a slot other than the current one. Keep an earlier slot available as a fallback.

Use separate EMS users or save locations for game instances that save concurrently. Switching EMS users cancels queued addon saves.

### Save slot names

| Save | EMS slot name |
| --- | --- |
| Autosave, count `0` | `<Profile>` |
| Autosave, count `N` | `<profile>_autosave_0` … `<profile>_autosave_<N-1>` |
| Manual save | `<profile>_manual_<name>` |
| Checkpoint | `<profile>_checkpoint`, or `<profile>_checkpoint_<slot name>` |

Generated names are lowercase, so names that differ only in case share a slot, and **Get Save Profile** may return `game1` for `Game1`. Compare profiles ignoring case, and don't end profile names with these suffixes or with EMS's backup suffix `_bak0`.

## Blueprint nodes

Subsystem nodes are on **EMS Autosave Subsystem**. Checkpoint actor nodes are on **EMS Checkpoint**.

| Task | Nodes |
| --- | --- |
| Save | **Request Autosave**, **Manual Save** |
| Load and list | **Load Save**, **Get Save Slots With Details**, **Get Save Slots**, **Get Save Slot Details**, **Is Save Load In Progress** |
| Checkpoints | **Load Last Checkpoint**, **Has Checkpoint**, **Get Current Checkpoint**, **Is Checkpoint Load In Progress** |
| Labels | **Set Autosave Display Name**, **Get Autosave Display Name**, **Set Save Slot Display Name** |
| Profiles | **Get Save Profile**, **Get Slot Profile** |
| Autosave control | **Add Autosave Blocker**, **Remove Autosave Blocker**, **Is Autosave Blocked**, **Is Autosave Active**, **Set Periodic Autosave Interval**, **Get Periodic Autosave Interval** |
| Custom files | **Add Carried Custom File**, **Remove Carried Custom File** |
| Checkpoint actor | **Activate Checkpoint**, **Reset Checkpoint**, **Was Activated This Session**, **Is Activation Pending** |

**Set Periodic Autosave Interval** applies to the current session only; `0` turns the timer off.

## Events

Bind these on **EMS Autosave Subsystem** before making a request. Handle an immediate rejection using the node's return value.

| Event | Meaning |
| --- | --- |
| **On Autosave Started** | An addon save is starting. |
| **On Autosave Completed** / **On Autosave Failed** | The save finished or failed. Also covers manual and checkpoint saves. |
| **On Checkpoint Activated** | A checkpoint activation was accepted. Also on the checkpoint actor. |
| **On Checkpoint Committed** | The checkpoint was saved. Fires after **On Autosave Completed**. |
| **On Checkpoint Loaded** / **On Checkpoint Load Failed** | A checkpoint load finished, failed, or was canceled. |
| **On Save Loaded** / **On Save Load Failed** | A **Load Save** finished, failed, or was canceled. |

Save events include a **Reason**, such as `Manual`, `Checkpoint`, or the value you passed to **Request Autosave** (default `Autosave`).

## Settings

### Project settings

**Project Settings → Easy Multi Save Addons → Autosave and Checkpoints**

| Setting | Default | Purpose |
| --- | --- | --- |
| **Enable Autosave** | On | Allows **Request Autosave** and automatic triggers. Manual saves and checkpoints work either way. |
| **Save Data Flags** | Player, Level | Choose at least one group for addon saves and loads. Select **Level** to save world actors and checkpoint activation state. |
| **Excluded Maps** | Empty | Maps where the addon never saves, such as menus and loading screens. |
| **Minimum Time Between Saves** | 5 s | Time an autosave or checkpoint waits after a successful save. `0` turns it off. Manual saves can start without this delay. |
| **Periodic Autosave Interval** | 0 s | Autosave on a timer. `0` turns it off. |
| **Autosave After Map Load** | Off | Request an autosave after normal map travel. |
| **Map Load Autosave Delay** | 1 s | Wait this long before requesting the map-load autosave. |
| **Automatic Saves Require Loaded Progress** | On | Hold periodic and after-map-load autosaves when the profile has existing saves that this session has neither loaded nor written. |
| **Autosave Slot Count** | 0 | See [Keep several autosaves](#keep-several-autosaves). |
| **Carried Custom Files** | Empty | Slot-bound EMS custom save files carried over when an addon save switches slots. |

### Checkpoint settings

Select an **EMS Checkpoint** in the level.

| Setting | Default | Purpose |
| --- | --- | --- |
| **Activate On Player Overlap** | On | Activate when a player pawn enters the trigger. |
| **Trigger Once** | On | Activate only once until **Reset Checkpoint**. |
| **Display Name** | Empty | Label shown in save menus. |
| **Checkpoint Slot Name** | Empty | Slot for this checkpoint's snapshot. Empty uses the shared default. |

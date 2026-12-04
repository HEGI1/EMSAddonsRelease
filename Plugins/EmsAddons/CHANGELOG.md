# Changelog

## 1.4.7 - 2026-12-04

### Fixed

- Failed saves preserve existing Level and other save files when a target slot is missing its `Slot.sav` metadata.

## 1.4.6 - 2026-12-02

### Fixed

- Packaged World Partition maps retain stable ISM, HISM, and foliage source identities across cell reloads and saves.
- World Partition actors wait for automatic startup loads that can replace their saved state. Runtime spawns can proceed during unrelated cell and player operations, and 2D Spatial Hash cells cover locations above their authored content.
- Recreated Blueprint placed actors have their placement ID during BeginPlay. Actors that destroy themselves during restoration retire their saved record, and cooked placements retain editor-authored scope restrictions.
- Chaos Geometry Collections preserve pieces still held in a partial cluster and initialize restored simulation state before handing it to the physics thread.
- An unstarted level sequence restores without evaluating or waiting for bindings. Loop counts from the native sequence player are saved.
- Actor Spawner preserves fresh BeginPlay transforms and external attachments during restore. World Partition streaming guards share physics-only support scans and combine visibility updates within a frame.
- A refused checkpoint load preserves any pending player placement. Autosave reports unsupported Easy Multi Save versions at compile time.

## 1.4.5 - 2026-12-02

### Changed

- **Autosave and Checkpoints:** streamlined the subsystem around a single explicit operation state machine (`Idle`, `Saving`, `FinishingPausedSave`, `TravelingToLoadSave`, `LoadingSave`, `TravelingToLoadCheckpoint`, `LoadingCheckpoint`), using a timer to watch addon-owned tasks and reducing re-entrancy complexity without requiring any changes to Easy Multi Save.
- **Autosave and Checkpoints:** removed **Autosave When Leaving Map**, paused-streaming auto-unpause/2-second waiting, playable `_bak0` backup continuation (EMS manages backups transparently while addon operations refuse reserved `_bak0` slot/user names), the `.ini` crash-recovery journal / unavailable-slot registry (use **Autosave Slot Count** `2` or more for mid-save crash resilience), external `Begin Play` load adoption (gate custom `Begin Play` loads with **Is Save Load In Progress** / **Is Checkpoint Load In Progress**), and legacy 1.1 checkpoint migration. See the upgrade notes in the Autosave and Checkpoints guide.

### Fixed

- **Autosave and Checkpoints** report the result of a paused save after EMS restores pause, so a save started by the callback can finish.
- **Autosave and Checkpoints:** failed saves, map travel, and orderly shutdown roll back overwrites of existing slots (including after EMS user switches), preserving the previous save and its EMS backups. A failed save into a new slot discards the incomplete target. Load nodes refuse requests while a rollback is pending for the selected EMS user.
- **Autosave and Checkpoints:** reject damaged archive headers that EMS could otherwise try to decompress as legacy saves, require a checkpoint's own record to be readable in a non-reserved primary slot, and drop unreadable, invalid, or rejected internal checkpoint records instead of carrying stale backups or blocking subsequent saves. Slot lists omit entries without slot info and refuse read-only backup users. Load nodes refuse damaged data with no usable backup and archives saved under an incompatible EMS **Multi-Level Saving** mode before travel, so a partial EMS load can no longer report success in these cases.
- **Autosave and Checkpoints:** EMS **Auto Backup Previous Data** is preserved across replaced carried custom files (including duplicate/aliased file entries), checkpoint records, and streaming `Level` overwrites (when `Level` is enabled in **Save Data Flags**), and metadata / carried-file reads fall back transparently to `_bak0` backups when a primary file is corrupt. Selecting a reserved `_bak0` slot on Desktop is refused consistently across all addon save, list, and checkpoint operations.
- **Autosave and Checkpoints:** completed saves mark the current slot live for the session so checkpoints streaming back in or re-entered after later autosaves never lock themselves; queued checkpoints wait until their own save starts before marking **Was Activated This Session** so intervening saves cannot lock uncommitted **Trigger Once** checkpoints; checkpoint actors update synchronously before **On Checkpoint Loaded** broadcasts so listeners calling **Reset Checkpoint** or **Activate Checkpoint** are never clobbered; and **On Autosave Completed** fires before **On Checkpoint Committed** so re-entrant saves keep balanced start/complete pairs.
- **Autosave and Checkpoints:** a failed or world-cleanup-interrupted same-map **Load Last Checkpoint** restores the previous slot and clears load-in-progress state before refreshing checkpoint triggers, `Load Save` / `Load Last Checkpoint` defer `ClearUserData` until the EMS load task actually starts (preserving live streaming caches on travel failure and keeping multi-level `SlotInfo.Levels` history intact), and addon-owned EMS save and load tasks register with the Game Instance and run a lightweight watchdog to recover cleanly if EMS destroys a task without broadcasting.
- **Autosave and Checkpoints:** **Set Save Slot Display Name** preserves existing EMS auto-backups, repeatable checkpoints persist `Was Activated This Session` across late-streaming World Partition cell loads, and `AEMSCheckpoint::EndPlay` clears any unclaimed restore-placement flag across hidden-level stream-out/stream-in cycles.

## 1.4.3 - 2026-12-01

### Fixed

- **Autosave and Checkpoints:** querying checkpoint state no longer caches `EMSCheckpoint` inside EMS's cached custom saves, so EMS **Save Custom** (with no object input) never creates phantom slots before the first save, fails while playing a read-only backup slot, or overwrites a checkpoint backup's record.
- **Autosave and Checkpoints:** **Load Save** and **Load Last Checkpoint** recover and report failure instead of staying stuck in progress if EMS silently destroys an active or adopted load task without firing completion or failure callbacks (such as World Partition canceling an initial load when a cell streams out).
- **Autosave and Checkpoints:** direct Level-only EMS loads (or slots without Player data) now mark the current slot loaded and unlock repeatable checkpoints, and **Load Save** / **Load Last Checkpoint** completion always marks session progress current for the loaded-progress guard.
- **Autosave and Checkpoints:** an interrupted or incomplete single-slot save with no other valid saves in the profile no longer blocks periodic or after-map-load autosaves under **Automatic Saves Require Loaded Progress**.
- **Autosave and Checkpoints:** **Has Checkpoint** and **Get Current Checkpoint** verify that the checkpoint's EMS slot still exists (matching **Load Last Checkpoint**), and discarding a failed or crashed save on console file systems also removes uncached slot metadata, checkpoint records, and carried custom files. **Is Checkpoint Load In Progress** is now grouped under **EMS Addons|Autosave and Checkpoints|Checkpoint** in Blueprint.

## 1.4.2 - 2026-11-29

### Fixed

- **Autosave and Checkpoints:** checkpoints and autosave requests wait for World Partition startup. The loaded-progress guard still holds periodic and map-load autosaves after automatic World Partition startup or while existing Player data is awaiting load.
- **Autosave and Checkpoints:** **Load Save** and **Load Last Checkpoint** honor EMS **Level Redirects**, including package paths, asset paths, and legacy short map names. Loads verify the slot switch and keep the initiating EMS user across travel. Reloading the current checkpoint also clears cached session data.
- **Autosave and Checkpoints:** invalid **Save Data Flags** are rejected before saving or opening a map. **Manual Save** and same-map **Load Last Checkpoint** report immediate rejection through their return value.
- **Autosave and Checkpoints:** carried custom files and checkpoint records keep their previous backups, including when the new save removes a file. Damaged primaries and incomplete retries preserve healthy backups. Writing labels and checkpoint records no longer creates empty slot backups or changes previous timestamps.
- **Autosave and Checkpoints:** slot details fall back to the save type inferred from the slot name when metadata is unreadable. Recovery verifies on-disk metadata before trusting a completion marker.
- **Autosave and Checkpoints:** **Reset Checkpoint** detaches pending or in-flight activations. **On Checkpoint Activated** fires before **On Autosave Started**. Clients cannot arm periodic autosaves.
- **Autosave and Checkpoints:** a successful direct EMS **Save Game Actors** call clears the incomplete status of the slot it wrote when it covers the configured save data. Completion uses the original slot and user even if the callback changes either.
- **Autosave and Checkpoints:** interrupted in-place autosaves keep partially written slots out of the save list, while saves rejected by EMS before writing keep the existing slot available. Player-only **Load Save** and **Load Last Checkpoint** proceed when EMS is already loading Level data on arrival, and cross-map **Load Last Checkpoint** adopts an arrival **Begin Play** EMS load (**Is Checkpoint Load In Progress** is now exposed to Blueprint). Repeatable and Player-only checkpoints unlock after **Load Save**, moved checkpoints keep their authored position on load, and slot metadata no longer enters EMS's cached custom saves.
- **Actor Spawner and World Partition:** managed actors honor EMS's **Auto Save Structs** (preserving Blueprint User-Defined Structs on actors, save components, and child actors). Unrelated streaming loads and Player-only EMS tasks no longer block **Spawn Actor**, **Spawn World Partition Runtime Actor**, or **Replace Instance**.
- **Actor Spawner:** **Spawn Actor** works from **On Restore Finished** while EMS is finishing the load. **Spawned Actor Id** persists without **Auto Save Structs**, and adopted duplicate actors appear in **Get All Spawned Actors** and work with **Destroy Spawned Actor** immediately.
- **Level Sequence:** deferred-spawned sequence actors preserve their authored **Auto Play** setting during restoration. Sequences with Spawnables no longer stall for the restore timeout waiting on Spawnable child bindings, paused boundary positions no longer wrap on restore, **Pause At End** sequences restore as paused, and **Play Looping** starts forward playback as documented.
- **World Partition Runtime and Placed Actors:** restoration honors EMS **Runtime Classes** redirects. Support checks recognize blocking collision on vehicle, destructible, and custom channels, and resting-contact traces detect sloped Landscapes. Runtime actors retain their gravity setting through streaming holds, restore immediately on load completion, and allow restore callbacks to change the actor list. Incremental **Load Game Actors** (`Full Reload` unchecked) preserves managed runtime and placed actors instead of resetting them, placed AI pawns with **Auto Possess AI** set to **Placed in World** keep their AI Controller after dormancy, and deferred placed-actor dormancy preserves its required support cell.
- **Instanced Meshes and Foliage:** loading an earlier save while a mutated sublevel or cell is hidden preserves its authored baseline. Generated replacement components clear inherited material overrides, attach properly when the source is the actor's root, and support up to 4096 replacement sources.
- **Geometry Collection:** in-place reloads from fractured to intact rebuild Chaos clusters and clear broken root state, and non-simulating collections restore immediately instead of timing out.
- **Physics Streaming Guard:** if gameplay re-enables gravity during a hold, a save records that updated setting. Releasing a hold clears any pending deferred character movement hold, and root-change detection ticks at a coarse interval instead of every frame.

## 1.4.0 - 2026-11-24

### Fixed

- **Autosave and Checkpoints:** with EMS's **Auto Backup Previous Data** enabled, saves that replace Level data while World Partition or level streaming persistence is active now back up the previous Level file before removing it.

## 1.3.7 - 2026-11-23

### Fixed

- **Build:** the plugin compiles with unity builds and precompiled headers turned off, as in Unreal's strict-includes plugin check. Several source files and public headers relied on engine headers that only a unity build or a shared precompiled header provided.
- **Autosave and Checkpoints:** with EMS's **Auto Backup Previous Data**, **Carried Custom Files** and the checkpoint record keep their backups. An addon save copied them into the slot it replaced with **Copy Save Slot**, which removed that slot's backups of them. EMS then had nothing to fall back on when such a file was damaged, and a loaded backup had no checkpoint.
- **Autosave and Checkpoints:** continuing a loaded EMS backup no longer changes the backup's label. The save into the slot the backup belongs to gave the backup the display name and save type of the slot's newer save. The backup now keeps its own.

### Documentation

- **Autosave and Checkpoints:** the EMS backups section now explains that EMS loads the backup of a damaged addon save file, that replaced Carried Custom Files and checkpoint records become backups, and what a continued backup keeps.

## 1.3.6 - 2026-11-23

### Compatibility

- **Requires Easy Multi Save 1.87.** EMS Addons now always requires the latest Easy Multi Save release. Building against an older EMS stops with a message naming the required version. Support for EMS 1.85 and 1.86 was removed.

### Fixed

- **Autosave and Checkpoints:** builds with Easy Multi Save 1.87. Autosave When Leaving Map relies on EMS's streaming cache, which keeps streamed-out actor data when the save fails.
- **Autosave and Checkpoints:** addon saves never write into or delete an EMS backup. EMS 1.87 resolves a slot name ending in `_bak0` to the read-only backup of another slot, so a **Manual Save** named `Old_bak0` would have targeted the backup of save `Old`, failed, and deleted that backup while cleaning up. With World Partition or level streaming it would have removed the backup's Level data before saving. **Manual Save** now refuses such names, a **Checkpoint Slot Name** like that uses the default checkpoint slot, **Set Save Slot Display Name** refuses backups, and no addon save starts while a backup EMS user is selected.
- **Autosave and Checkpoints:** a game continued from a loaded EMS backup keeps saving into the profile of the slot the backup belongs to. **Get Slot Profile** treated the backup as a profile of its own, so later autosaves would have started an unrelated set of slots. Autosave rotation also never replaces the slot whose backup is being played, **Load Last Checkpoint** reloads a loaded checkpoint backup, and **Get Save Slot Details** names a backup like the slot it backs up.
- **Autosave and Checkpoints:** continuing a loaded EMS backup no longer overwrites that backup. With **Autosave Slot Count** `0` or `1` (or a manual or checkpoint save of the same name), the next save writes the slot the backup belongs to, and EMS's auto backup replaced the loaded backup with that slot's previous save, file by file. A failed save then returned the game to that mix and deleted the slot. The save now restores the backup onto its slot first (EMS **Copy Save Slot**, which keeps the backup), so the backup stays as it was and a failed save returns to it intact. The slot's newer save is replaced.
- **Autosave and Checkpoints:** a 1.1 checkpoint record in a loaded EMS backup no longer blocks every autosave. Carrying it forward tried to upgrade the record inside the read-only backup. It is now upgraded in the new slot and names the backup's own slot, which ends the checkpoint once that slot is saved over. A save never carries a checkpoint whose save it is replacing.

### Documentation

- **README:** Easy Multi Save 1.87 is required; EMS Addons always requires the latest EMS release.
- **Autosave and Checkpoints:** documented how EMS backups are handled and removed the EMS 1.85/1.86 streaming notes.

## 1.3.5 - 2026-11-15

### Documentation

- **README:** simplified the Easy Multi Save requirement to 1.85 or newer; Autosave and Checkpoints streaming details remain in its guide.

## 1.3.4 - 2026-11-15

### Documentation

- **README:** Easy Multi Save 1.86 or newer is recommended; 1.85 is the minimum.
- **World Partition Placed Actors:** documented **Is Capturing Authored Defaults**.
- **Autosave and Checkpoints:** clarified completed-save recovery and the limit on concurrent game-instance writes.
- **Geometry Collection:** clarified restore retries and simulation being disabled after an unrecoverable physics synchronization failure.

### Added

- **Physics Streaming Guard:** characters are now held too. Their Character Movement is set to None while the ground under them is unloaded and restored afterwards. This only happens where movement is authoritative (standalone or server). An AI's active **Move To** is paused for the hold and resumed afterwards. A character standing on a walkable floor counts as supported, ledges included.
- **Physics Streaming Guard:** player pawns and AI-possessed Characters receive a guard automatically. Project setting: **Easy Multi Save Addons > Physics Streaming Guard** (**Guard Player Pawns**, **Guard AI Characters**, both on by default).
- **Physics Streaming Guard:** **Reevaluate Streaming Support** Blueprint node.
- **Autosave and Checkpoints:** **Automatic Saves Require Loaded Progress** project setting, on by default. The periodic and after-map-load triggers wait while the profile has saved progress that this game session has neither loaded nor written, so a freshly opened map is not stored as the newest save. Request Autosave, Manual Save and checkpoints are not affected.
- **World Partition Placed Actors:** **Is Capturing Authored Defaults** node on the placed subsystem. The authored state of a placed actor is read before its Begin Play, which runs its Actor Pre Save and Actor Saved events early; those events can check this node.

### Fixed

- **Physics Streaming Guard:** a walking character moved with `SetActorLocation` (an EMS load, a checkpoint restore) is no longer treated as standing on the floor it left. Character Movement keeps that old floor until it next runs, which on a server for a remote player can be after the check, so the player could fall through a destination that was still streaming in. A floor whose collision has gone no longer counts either.
- **Physics Streaming Guard:** teleporting an already held actor starts a fresh arrival check and grace period without losing its original gravity flag. Characters switched to Falling by `TeleportTo` are held again at an unloaded destination. Hidden conventional sublevels no longer cause arrival holds to expire while World Partition content is still requested. Blocking support using Vehicle, Pawn, Destructible or custom object channels is now detected too.
- **Physics Streaming Guard:** the missing-ground check now also runs after a teleport, so an EMS load, a checkpoint restore or a gameplay teleport into an area that is still streaming in no longer drops the actor or player through the world.
- **Physics Streaming Guard (World Partition):** an actor is no longer released while an unloaded cell still has content below it. Floors larger than their own cell previously counted as loaded once the cells at the actor's location were active.
- **Physics Streaming Guard (World Partition):** an actor spawned or teleported above a floor that is still streaming in is held even when other ground is loaded far below, instead of falling past the missing floor.
- **Physics Streaming Guard:** arrival holds also protect against distant ground under missing conventional sublevels, release characters when a narrow ledge returns, and check resting support for each simulating body. Arrival holds waiting for content that is not requested expire after a grace period. With conventional sublevels, an actor arriving in midair over loaded ground is not held when no hidden sublevel is requested to load. Fast movement across a long frame no longer counts as a teleport.
- **Physics Streaming Guard:** triggers, physics volumes and other overlap-only collision no longer count as ground. An actor or player inside or above a trigger was previously treated as supported and could fall through a floor that was still streaming in, and an actor resting inside a trigger was not held when its floor streamed out. Only collision that blocks the actor counts now.
- **Physics Streaming Guard (World Partition):** cells streaming out elsewhere no longer hold an actor or player that arrives in midair over a loaded floor. A departing cell only matters where its content lies below the actor.
- **Physics Streaming Guard (World Partition with sublevels):** a hidden sublevel that nobody requested no longer holds an actor or player arriving in midair over loaded ground for the whole grace period. Once the World Partition cells below are loaded, the actor falls onto that ground right away, as it does in a world with sublevels only.
- **Physics Streaming Guard:** releasing a held body no longer switches gravity back off when gameplay switched it on during the hold.
- **Autosave and Checkpoints:** the recovery that runs at game start no longer deletes a save that had in fact completed. Each save now records its id in the slot's metadata as its last write, and a recovery journal naming that id is discarded instead of applied. Recovery also leaves a journal alone while the game instance that wrote it is still running.
- **Autosave and Checkpoints:** a warning is logged once when the save journal cannot be written to the config file, where the interrupted-save recovery would otherwise be lost silently. A completed save now writes that file once instead of twice.
- **Actor Spawner:** a copy of a spawned actor that carries its tags, such as one spawned from it as a template, is no longer destroyed at the next save. It is adopted with its own ID and stable name so references saved after adoption keep resolving after load.
- **Autosave and Checkpoints:** a checkpoint's completion marker is written after its checkpoint record, so failed record writes cannot make recovery keep an incomplete checkpoint. Recovery checks the marker on disk.
- **Autosave and Checkpoints:** shutting down an idle second game instance, or saving its current slot again, no longer clears a recovery journal owned by another running instance.
- **Autosave and Checkpoints:** when a checkpoint's record is written but its completion marker is not, the record is reverted, so later saves keep the previous checkpoint instead of carrying the failed one along.
- **Geometry Collection:** a restore whose physics synchronization fails right after the game-thread state was applied is retried within the restore budget instead of failing at once with simulation disabled.
- **World Partition placed and runtime actors:** dormant records are checked against one snapshot of cell visibility per pass instead of walking every cell for every record, and cell queries no longer build a debug name per candidate.
- **Instances:** a save skips the full rebuild and diff of sources whose instance data has not changed since their delta was last captured.
- **Instances:** capture stamps are released when sources leave discovery or stream out, keeping the optimization's cache limited to loaded sources.
- **World Partition:** the runtime manager no longer assumes a valid world when it forwards save and load events to the placed subsystem.

## 1.3.2 - 2026-11-12

### Documentation

- Streamlined all addon guides around a quick start and a short "Good to know" list, with details kept out of the way.
- **World Partition Placed and Runtime Actors:** EMS **Basic** and **Full** multi-level saving both keep several World Partition maps in one slot. The guides previously named only Full.
- **README:** EMS 1.86 or newer is required for Autosave and Checkpoints with World Partition or level streaming. The plugin to enable is listed as **Easy Multi Save Addons**.

## 1.3.0 - 2026-11-12

### Fixed

- **World Partition runtime and placed actors:** save the shared manager per map instead of as an EMS traveling Persistent Actor. Basic/Full saves keep maps separate, including when saving an ordinary map. Map ownership checks reject foreign records and respect EMS level redirects.

### Compatibility

- **Existing World Partition saves:** records without map ownership are rejected with a warning, including old single-map saves. Managed runtime actors are not restored; placed actors return to authored defaults, including previously destroyed placements. Save again to write map-scoped state.

## 1.2.8 - 2026-11-12

### Fixed

- **Autosave and Checkpoints:** a World Partition cell or sub-level streaming in is no longer treated like a game load. During those frames a checkpoint entered by the player was ignored until they left and re-entered it, **Request Autosave** (including the periodic trigger) returned false, and a request waiting for the minimum interval or a blocker was canceled without an event. The save now waits for the streaming load and then runs. A real EMS game load still refuses and cancels as before.
- **Autosave and Checkpoints:** **Manual Save** refuses a **Save Name** of which EMS stores no character, such as `??`. Its slot was `<profile>_manual_`, which is outside the profile: once current, **Get Save Slots** listed only that slot, and with **Autosave Slot Count** 0 later autosaves kept writing into it. A **Checkpoint Slot Name** like that now selects the default checkpoint slot.
- **Autosave rotation:** with **Autosave Slot Count** 3 or more, a slot known to be incomplete is replaced before any complete save. A canceled or cut-off save could leave it with the newest time, so two complete saves were overwritten first.
- **Load Last Checkpoint:** when EMS fails to load a checkpoint on the current map, the slot of the progress still running becomes current again, as it already did when the load could not start. Previously the checkpoint slot stayed current and later saves carried its custom files.
- **Failed saves:** when the addon cannot complete a save that EMS reported as successful and EMS also refuses the switch back, the recovery journal now survives EMS's own success event, so the next start returns to the last complete save. That event also no longer counts as a successful save for the minimum interval.

## 1.2.7 - 2026-11-11

### Added

- **Autosave and Checkpoints:** **Excluded Maps** setting for the main menu, front-end and loading maps. The addon never saves on them: **Request Autosave**, **Manual Save** and checkpoint activation are refused, periodic and after-load autosaves are not armed, and **Autosave When Leaving Map** skips travel away from them. **Load Save** and **Load Last Checkpoint** still work there.

### Fixed

- **Autosave preparation:** persist user-scoped target exclusions before checkpoint/custom-file writes in async and synchronous map-leave saves. Canceled starts, partial carried-file copies and failed cleanup can no longer expose mixed snapshots through addon menus or loads after returning to the previous slot or restarting. Complete addon replacements restore availability.
- **Running saves:** the target exclusion no longer applies while its save is still running. **Get Save Slots**, **Get Save Slot Details**, **Has Checkpoint** and **Get Current Checkpoint** keep reporting the slot being written and its carried checkpoint; previously every autosave briefly hid them, including the only slot with **Autosave Slot Count** 0. Failed, canceled and interrupted targets stay excluded as before.
- **Pause menus:** ordinary Level-only disk saves are treated as conflicts and leave the game paused. Only identifiable streaming loads are waited out; EMS 1.85/1.86 keep the flags identifying memory-only streaming saves private, so those saves also require unpausing first.
- **Persistence edge cases:** generated instance replacements remain reconstructible after loading older saves; checkpoint references reject overwritten activations; placed save callbacks commit runtime actor deaths before serialization; held physics objects resume after movement onto loaded ground; deferred pause-menu operations stay bound to their original EMS user and slot and report failure once.
- **Autosave and Checkpoints:** automatic autosaves could save a main menu or loading map into the last played profile, because EMS keeps that slot current. With **Autosave Slot Count** 0 this replaced the player's progress, and **Load Save** or Continue then opened the menu. List such maps in **Excluded Maps**.
- **Autosave and Checkpoints:** **Manual Save**, **Load Save** and a map-changing **Load Last Checkpoint** no longer fail from a pause menu when the pause stopped an EMS streaming load mid-task (World Partition or level streaming). The request is accepted; the game runs until that work finishes (at most 2 seconds), pauses again and the request runs.

### Documentation

- **Autosave and Checkpoints:** autosave blockers are cleared when the map changes, including blockers added from the Game Instance.

## 1.2.6 - 2026-11-10

### Documentation

- **Autosave and Checkpoints:** shortened the display-name reference, grouped failure/recovery rules, and clarified incomplete-slot filtering, single-slot reuse and EMS 1.85/1.86 streaming behavior.

### Fixed

- **Autosave and Checkpoints:** pending requests and save-start revalidation are bound to the EMS user; cleanup cannot roll back or delete another user's same-named slot.
- **Autosave failure handling:** verifies fresh Slot Info and removal of stale streaming Level data, preflights carried source files, and excludes incomplete targets from addon menus and loads when preparation or cleanup fails. A successful replacement clears the session exclusion.
- **Checkpoint and crash recovery:** keeps the save journal through checkpoint-record persistence, discards targets whose record failed, retains recovery journals when switching back is refused, and reports deletion failures accurately. Recovery deletion remains best effort across process restarts.

## 1.2.5 - 2026-11-10

### Documentation

- **Autosave and Checkpoints:** describes that manual save names and **Checkpoint Slot Name** values differing only in case share one slot, and that **Get Save Profile** returns the lowercase profile after a save to a generated slot.

## 1.2.4 - 2026-11-10

### Changed

- **Autosave and Checkpoints:** generated autosave, manual, and checkpoint slot IDs are lowercase. Existing mixed-case slots are reused with their original paths; display-name capitalization is preserved.

### Added

- **Autosave and Checkpoints:** persistent display names independent of EMS slot identifiers. Checkpoints use their **Display Name**; **Manual Save** and **Request Autosave** accept an optional **Display Name**. **Set Autosave Display Name** supplies the location label for future automatic saves.
- **Get Save Slots With Details**, **Get Save Slot Details**, and **Set Save Slot Display Name** support save menus and label-only renaming. Renaming preserves timestamps and rotation order. Existing saves receive fallback labels without migration; duplicate aliases are allowed.

### Maintenance

- **Release checks:** publisher integration tests follow the current plugin version instead of assuming a fixed release number. Version metadata continues to be applied only when publishing.

## 1.2.3 - 2026-11-09

### Documentation

- **Autosave and Checkpoints:** describes that a save without Level in **Save Data Flags** leaves the replaced slot without Level data under streaming, and that a save whose switch back EMS refuses is recovered on the next start.

## 1.2.2 - 2026-11-09

### Fixed

- **Autosave and Checkpoints:** when an **On Autosave Started** callback starts another EMS operation, or a map-leave save is aborted, and EMS refuses the switch back to the previous slot, the interrupted-save record is kept, so the next start still returns to the previous slot.

### Notes

- **Autosave and Checkpoints:** with World Partition or level streaming, a save whose **Save Data Flags** do not include Level also removes the replaced slot's old Level data. Keeping it would make streamed cells reload that older state into the running world. The slot has no Level data until the game saves Level data to it again.

## 1.2.1 - 2026-11-07

### Fixed

- **Autosave and Checkpoints:** works with the final Easy Multi Save 1.86, which changed how slot switches treat streaming. With World Partition or level streaming, a save that replaces an existing slot first deletes that slot's old Level data, so streamed cells keep restoring from memory after the save. Until the save finishes, that slot cannot be loaded.

## 1.2.0 - 2026-11-07

### Added

- **Autosave and Checkpoints:** save slots. Each save is an ordinary EMS slot of the current profile and becomes the current slot, so a normal EMS load continues from the newest save.
  - **Autosave Slot Count** rotates autosaves through `<Profile>_Autosave_0` to `<Profile>_Autosave_<N-1>`. Zero (default) keeps 1.1 behavior.
  - **Manual Save** writes `<Profile>_Manual_<Name>`.
  - **Load Save**, **Get Save Slots**, **Get Save Profile**, **Get Slot Profile**, **On Save Loaded** and **On Save Load Failed** load and list saves.
  - **Carried Custom Files** and **Add Carried Custom File** carry slot-bound custom saves into each new save.
  - After an interrupted save to a different slot, the next start can return to the previous existing slot and delete the incomplete slot. A later complete save of that slot, including the game's own **Save Game Actors**, keeps it.
  - When EMS reports that a save to a different slot failed, the addon returns to the previous slot and deletes the incomplete slot, so **Get Save Slots** never lists it and **Load Save** never loads it.
  - Requires EMS 1.86 for World Partition and level streaming. With EMS 1.85 the addon logs a warning, because switching slots there clears memory loading.

### Changed

- **Autosave and Checkpoints:** new checkpoints save into their own slot, `<Profile>_Checkpoint` or `<Profile>_Checkpoint_<Checkpoint Slot Name>`. Later addon saves retain a reference to the checkpoint. Loadable 1.1 checkpoints remain in their original slots until those slots are overwritten.

### Fixed

- **Autosave and Checkpoints:** in Play In Editor, a checkpoint read back from a save no longer fails to match its map, so **Load Last Checkpoint** loads it instead of travelling to the wrong world.
- **Autosave and Checkpoints:** checkpoint triggers are re-armed after a save is loaded.
- **Autosave and Checkpoints:** when **Load Last Checkpoint** cannot open the checkpoint's map, it reports **On Checkpoint Load Failed** and returns to the previous slot. Previously the load stayed pending and blocked later autosaves.
- **Autosave and Checkpoints:** while the game is paused, **Load Last Checkpoint** for a checkpoint on the current map returns false and changes nothing, because EMS does not load during pause. Unpause first. Checkpoints on another map still load, since opening the map ends the pause.
- **Physics:** the streaming guard no longer holds a body spawned over a real void once the world below has loaded (World Partition, or maps whose streamed sublevels are all visible); the body falls instead of hanging in the air.
- **Physics:** the streaming guard checks the whole footprint of each simulating body, so wide or overhanging bodies and broken Geometry Collections are held when the floor they rest on streams out.

## 1.1.2 - 2026-11-04

### Added

- **World Partition Placed Actors:** save and restore editor-placed actors as they move between World Partition cells. Add **EMS World Partition Placed Component** to an eligible placed actor; its non-spatial setting is enforced automatically.

### Changed

- **Actor Spawner:** ordinary gameplay spawns are blocked while EMS is busy, with restoration callbacks retaining their supported reentrant behavior.
- **Instanced Meshes and Foliage:** **Replace Instance** now refuses changes during an EMS save or load. Retry once the operation completes.

### Improved

- **World Partition:** more reliable restoration when an actor's supporting streamed geometry disappears, including overlapping cells.
- **Physics Streaming Guard:** preserves intended gravity when used with World Partition Placed Actors.
- **Managed actors and instances:** more reliable persistence during asynchronous saves, loads, and streaming transitions.

### Fixed

- **World Partition Placed Actors:** gameplay destruction and earlier saves now restore the correct state across streaming and map reloads.
- **World Partition Runtime Actors:** actors wait for their supporting streamed geometry before returning after load.
- **Actor Spawner and World Partition:** managed actor removals triggered by restoration callbacks are saved correctly.

## 1.1.0 - 2026-11-02

### Improved

- **Instanced Meshes and Foliage:** streamlined streaming discovery and replacement reconstruction to process arriving levels instead of rescanning the world. Unloaded sources release unused caches while modified baselines remain available for restoration.
- **World Partition Runtime Actors:** improved dormant-actor recovery when generated cells change, reduced repeated work for unrestorable records, and hardened automatic manager and actor ownership cleanup.
- **Level Sequence:** refined loop tracking for reverse playback and multiple wraps in one update. Restored runs honor their remaining repeats without changing the authored loop count for later playback.
- **Autosave and Checkpoints:** checkpoints can activate for other players while the EMS-configured pawn is unavailable, while still suppressing startup overlaps and placing that pawn safely when it appears.

### Fixed

- **Instanced Meshes and Foliage:** preserved saved deltas across streaming arrival and next-tick reconciliation. Conflicting gameplay writes or replacements wait for affected sources and targets, and restore-status queries report `Pending` while queued work remains.
- **Instanced Meshes and Foliage:** corrected gameplay-value association after external transform edits, duplicate-key changes, and instance replacement or regrowth. Incompatible saved deltas produce a warning when a later capture uses live state; unusually large instance scales no longer overflow identity keys.
- **Actor Spawner and World Partition Runtime Actors:** restored actors reclaim stable names even before destroyed predecessors are garbage-collected. Actor Spawner also retains actors created by restore callbacks.
- **World Partition Runtime Actors:** support detection includes level-owned collision, including BSP and character movement-base components without an actor owner, so actors are captured before their supporting cell disappears.
- **Physics Streaming Guard:** recognizes BSP as support at startup and during level streaming, and ignores collision from departing levels when finding remaining support.
- **Autosave and Checkpoints:** corrected paused-state restoration after canceled saves, checkpoint failure notifications, and clearing of superseded checkpoints during map-leave saves. Checkpoint activation supports any player's pawn and restores the EMS-selected pawn.
- **Checkpoint and Actor Spawner identities:** **Move to Level** preserves persistent IDs; **Copy Actors to Level** and direct editor text imports generate new IDs.
- **Level Sequence:** preserves playback direction for stopped and finished sequences without starting playback, and retains saved state when EMS or binding waits expire instead of reverting to autoplay.
- **Geometry Collection:** restoration allows approximately five seconds of game time for Chaos readiness and retains saved data when restoration cannot complete.

## 1.0.0 - 2026-09-20

### Added

- Initial stable 1.0 release.

## 0.5.9 - 2026-09-20

### Fixed

- **Actor Spawner:** spawning from a child's save callback now returns no actor or ID while capture is running, preventing incomplete child records from being written into the save. Retry the spawn after saving completes.
- **Level Sequence:** pausing and resuming now preserves the requested runtime loop count and completed-loop progress, including paused playback restored from a save.
- **Level Sequence:** actors restored through Actor Spawner or World Partition Runtime Actors now finish deferred playback restoration after EMS loading becomes idle, without waiting for an EMS loaded-actor list that excludes managed children.
- **Autosave and Checkpoints:** replacing a queued checkpoint now updates the queue before firing failure callbacks, so a listener that retries the canceled checkpoint cannot leave it permanently activation-pending without a queued save.
- **Autosave and Checkpoints:** autosave callbacks can no longer start overlapping addon EMS saves. Normal async saves keep a stable task across the start callback, while map-leave saves keep their synchronous reservation through addon and EMS completion callbacks and revalidate the outgoing save state before writing.
- **World Partition Runtime Actors:** unloading the last visible generated cell now retains the departing cell as coverage evidence while excluding it from visibility, so the actor becomes dormant immediately instead of normally waiting for the one-second reconciliation fallback.
- **Instanced Meshes and Foliage:** capture now applies the 500,000-change safety limit to the final merged delta set, including retained streamed-out or skipped sources, and preserves the complete previous saved delta set when the merged limit is exceeded.
- **Level Sequence:** a save taken while playback restoration is waiting for EMS or bindings now preserves the loaded state instead of capturing the temporarily stopped player.
- **Instanced Meshes and Foliage:** replacement requests with invalid transform offsets or invalid composed transforms are rejected before creating a replacement or removing the original instance.

## 0.5.4 - 2026-08-30

### Improved

- **Instanced Meshes and Foliage:** ISM/HISM/foliage sources in a World Partition world now identify their owning actor by Unreal's stable actor-instance GUID instead of an object path into the runtime cell's transient package. Streaming and reloading a cell no longer risks matching a saved delta to the wrong actor or losing it entirely.
- **Instanced Meshes and Foliage:** a streaming level's instances are now captured just before Unreal tears its components down, instead of after, and restored only once the level has both arrived and finished registering its components. This removes a whole-world foliage rescan on every streaming event and a source of missed captures on World Partition cell unload.
- **Actor Spawner:** a restored actor now runs **Actor Pre Load** before its Construction Script and Begin Play, matching how EMS Core respawns its own runtime actors.
- **World Partition Runtime Actors:** a restored managed actor now runs **Actor Pre Load** before its Construction Script and Begin Play, matching EMS Core.

### Fixed

- **Instanced Meshes and Foliage:** World Partition instance saves made before this release are no longer valid and will not restore. Re-place or re-capture affected sources after updating.
- **Instanced Meshes and Foliage:** a replacement created while another World Partition cell finishes streaming no longer gets reconciled away as an unrestored source.
- **Actor Spawner:** a restored actor whose saved state fails to load is discarded instead of being left with **Actor Pre Load** raised and **Actor Loaded** never delivered. Its record is kept for the next restore.
- **Autosave and Checkpoints:** a Trigger Once checkpoint rebuilt by a respawn or a streamed-level reload no longer reports a second activation when its committed checkpoint already matches. **On Checkpoint Activated** now fires only for accepted activations.
- **Instanced Meshes and Foliage:** hiding and showing a World Partition cell no longer reclassifies its live replaced instances as authored baseline content. Changed sources retain their original baseline until the manager leaves the world.
- **Physics Streaming Guard:** the Begin Play missing-world check no longer runs in a static world with no World Partition streaming and no streamed sublevels, so a simulating actor placed over empty space is not frozen with gravity off forever. World Partition and conventional streamed-sublevel worlds keep the check.
- **Actor Spawner:** a restored actor that fails its state load, or is no longer the actor bound to its record afterward, is no longer counted as restored.
- **Autosave and Checkpoints:** activating a checkpoint no longer broadcasts **On Checkpoint Activated** if the checkpoint actor was destroyed by the activation's own save.

## 0.2.9 - 2026-08-20

### Added

- **Instanced Meshes and Foliage:** **Replace Instance** replaces one managed ISM, HISM, or painted Static Mesh Foliage instance using compact replacement settings for the mesh, optional local transform offset, and scale preservation. The manager routes the replacement internally, preserves custom data and per-instance gameplay values, and recreates generated replacement sources for later streaming and load operations. Authored Foliage Types are never modified: a replaced foliage instance moves to a target the manager owns on the Instanced Foliage Actor.
- **World Partition Runtime Actors:** **Get World Partition Runtime Actors** returns the currently live managed actors, not just their count.
- **World Partition Runtime Actors:** **Is Managed Actor Removal In Progress** lets a managed actor tell, from **End Play**, that EMSAddons is removing it rather than gameplay destroying it. Documented alongside a pattern for NPCs that own an AI Controller.
- **Physics Streaming Guard:** new **EMS Physics Streaming Guard** component. Added to any actor with simulating physics, it holds that actor in place while the geometry underneath it is streamed out, and releases it as soon as the world below is loaded again. It reacts to streaming events rather than polling, and never freezes an actor that is simply airborne over loaded geometry.
- **Autosave and Checkpoints:** **Autosave When Leaving Map** optionally saves the current EMS Player/Level data synchronously immediately before normal map travel. It reuses EMS's native save preparation and Multi-Level merge path, ignores the minimum autosave interval, and skips safely during checkpoint travel, active EMS tasks, blockers, or unsafe streaming.

### Improved

- **Instanced Meshes and Foliage:** streamlined the Blueprint gameplay-state API to tagged value operations. The complete per-instance gameplay-data container remains internal to C++ and persistence.
- **World Partition Runtime Actors:** managed Pawns now clean up their orphaned non-player Controller automatically when EMSAddons removes them. Restored Pawns continue to use Unreal's native **Auto Possess AI** behavior; no controller persistence or extra NPC system is added.
- **Instanced Meshes and Foliage:** merged the separate **EMS Foliage Manager** into **EMS Instance Manager**. One manager now handles ISM, HISM, and painted Static Mesh Foliage, reducing setup to a single persistent manager. Existing development levels using an **EMS Foliage Manager** must replace it with an **EMS Instance Manager**.

### Fixed

- **Geometry Collection Persistence:** **EMS Geometry Collection Actor** no longer falls out of a World Partition world when the floor beneath it streams out. It now carries an **EMS Physics Streaming Guard**, so it holds position while nothing is loaded below it instead of being saved somewhere under the world.
- **Actor Spawner:** made restore safe when actor load callbacks spawn through the same spawner and modify its manifest.
- **World Partition Runtime Actors:** pre-save capture now runs on the game thread when EMS Multi-Thread Saving is enabled.
- **World Partition Runtime Actors:** **Spawn World Partition Runtime Actor** no longer rejects every spawn in a partitioned world. The cell query used a zero radius, which matches no cells at all, so every location appeared to have no visible cell.
- **World Partition Runtime Actors:** managed actors no longer disappear while the world around them stays loaded. Cell ownership is now treated as coverage: an actor stays live for as long as any visible supported cell covers its location, instead of binding it to one chosen cell whose visibility could change independently.
- **World Partition Runtime Actors:** spawning while a save or load is in progress, including the initial World Partition load, is now rejected with a warning instead of producing an actor that the load immediately destroys.
- **World Partition Runtime Actors:** a load that destroys live managed actors now says so in the log.
- **Autosave and Checkpoints:** **EMS Checkpoint** now implements EMS's Actor Save Interface, so it participates in normal (non-checkpoint) Save/Load Game Actors like any other addon actor. Previously it did not, so a **Trigger Once** checkpoint's already-activated state existed only in memory: a later unrelated save superseded the one stored checkpoint record, and reloading let the player trigger the same checkpoint again.

## 0.2.0 - 2026-08-11

### Added

- **Autosave and Checkpoints** with configurable EMS save content, periodic autosaves, post-map-load autosaves, blockers, checkpoint activation, and cross-map checkpoint loading.
- **World Partition Runtime Actors** with **Spawn World Partition Runtime Actor**. Managed actors follow World Partition streaming from their current location without requiring a placed manager.
- Shared restore-status Blueprint nodes: **Is EMS Addon Restore Complete** and **Get EMS Addon Restore Result**.
- Persistent per-instance gameplay data for ISM/HISM and foliage instances.
- `EMS.IgnoreInstances` opt-out tag for actors and components.

### Improved

- **Actor Spawner** now uses one placeable spawner for runtime actors that must inherit exact streamed-level or World Partition cell ownership. Spawn, capture, removal, and restore are transactional.
- **Instanced Meshes and Foliage** now share one persistence path for project-owned ISM/HISM components and painted Static Mesh Foliage.
- **Level Sequence** restore now treats playback position, play rate, direction, and finished state as one coherent saved state.
- Addon persistence uses one server-authoritative rule and marshals save-time actor/component access to the game thread where required.
- Placeable workflow actors include editor-only billboard sprites and the Blueprint surface was reduced to workflow-relevant nodes.

### Fixed

- Streamed hide/show no longer leaves Geometry Collection, Level Sequence, or Instance/Foliage managers unable to capture or restore.
- Autosave retries no longer recurse when an EMS async save task cannot start.
- Checkpoint startup/load overlap no longer causes an immediate unintended save.
- **Load Last Checkpoint** restores the player to the checkpoint trigger center, including when the checkpoint streams in after the EMS load completes.
- Loading cancels pending addon autosaves so restored state is not immediately overwritten.
- Repeatable checkpoints create a fresh checkpoint save on genuine re-entry.
- Slot/user changes correctly cancel stale checkpoint work.
- Instanced mesh and foliage capture/restore now consistently follow server authority.
- Actor Spawner no longer keeps references into its manifest across gameplay callbacks that can modify it.
- **Destroy Spawned Actor** retains the persistent record when the live actor cannot actually be destroyed.
- Level Sequence state now serializes independently of EMS **Auto Save Structs** and authored autoplay no longer races or stalls during restore.
- Client-side addon restores report **Skipped** when persistence authority is intentionally absent.

### Supported scope

- Checkpoints use the current EMS save slot; a later normal **Save Game Actors** operation supersedes the current checkpoint.
- Instance changes are persistent but are not replicated by EMSAddons.
- Painted Static Mesh Foliage is supported. Actor Foliage, Landscape Grass, PCG output, procedural regeneration, GPU-only instances, and instance replication are outside the supported scope.
- World Partition Runtime Actors do not currently provide HLOD or Data-Layer-specific ownership.

## 0.1.0 - 2026-07-29

- Added the initial EMSAddons plugin modules and experimental persistence workflows for runtime actors, Geometry Collections, Level Sequences, ISM/HISM components, and painted foliage.

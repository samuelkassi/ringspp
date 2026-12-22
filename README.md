# Rings ++ (beta)

**Race your personal best on Rocket League rings maps.** Rings ++ is a BakkesMod plugin that records your runs and replays one alongside you as a ghost. Race your fastest finish, pick a saved attempt or import a friend's recording.

The overlay shows your level, deaths, run time and splits. Rings ++ also saves your times, speed, boost and air roll stats to CSV so you can track progress across sessions.

**Version 0.9.0 beta** is the first public release. One player has tested the four maps below in their default modes using the Underpass swap. [Reports from other setups](#feedback) are especially useful.

## Supported maps

| Map | Levels | Time | Deaths |
|---|---|---|---|
| Neon Heights Rings (Lethamyr) | 20 | accumulated game frame times, checked against map timer | map counter |
| Ice Rings (Lethamyr) | 20 | world time, checked against map timer | map counter |
| Medieval Rings (Lethamyr) | 20 | world time, checked against map timer | map counter |
| Speed Rings 3 (dmc) | 14 | plugin clock from the timer trigger or ramp fallback | counted from respawns |

On the three Lethamyr maps the run clock stops while the game is paused. On Speed Rings 3 paused time counts, as it does on the map's own timer. If the plugin's run time and the map's timer differ by more than 1.5 seconds when you clear a level, the F6 console says so when the run ends.

After level 1, resetting to your checkpoint keeps the run clock, splits and ghost going together. Resetting on level 1 ends the attempt. If the map timer stays active on level 1, reload the map to start fresh.

On the Lethamyr maps, Rings ++ reads the mode (Normal, Hard or Impossible) from the map and saves it with the run.

## Getting started

1. Install Rings ++ from BakkesPlugins, or download `ringspp.dll` from [GitHub Releases](https://github.com/samuelkassi/ringspp/releases). For a manual install, close Rocket League before copying the DLL to the BakkesMod `plugins` folder. Launch the game and enable Rings ++ in **F2 > Plugins > Plugin Manager**.
2. Load a supported map in Free Play. With the overlay enabled, look for the map name. Check the F6 console if it doesn't appear.
3. Play a run. Logging and recording are on by default. The timer starts on level 1 and the attempt ends when you finish, restart level 1, reload the map or leave.
4. To race a saved attempt, open **F2 > Plugins > Rings ++**, enable **Race a ghost** and choose a **Run** on the **Ghost** tab. Reload the map if a switch is queued.

## F2 settings

**Log runs**, **Show overlay** and **Race a ghost** stay visible on every tab. You can hide the overlay while continuing to log runs.

| Tab | What you can change |
|---|---|
| **Ghost** | Pick or import a run, change boost and appearance, or show the ghost's path, inputs and deaths under **Driving aids**. |
| **Overlay** | Choose which splits to show, what to compare against, and where the overlay appears. |
| **Files** | Choose the CSV folder, rebuild `runs.csv`, set your recording name, choose which recordings to keep and adjust the air roll label. |
| **Maps** | Set per-map thresholds and configure an optional map state file. |

## Racing a ghost

By default, Rings ++ saves completed and partial attempts as `.rlghost` files in `<BakkesMod data folder>/ringspp/maps`, one folder per map. You can race a partial attempt before you have a personal best (PB). The automatic PB option picks up a new best after a map reload.

The ghost starts with you. Turn **Race a ghost** off to hide it during a run. Turn it back on to resume at the current run time. **Show ghost boost** changes the exhaust immediately and leaves your own boost alone. Reload the map after changing **Boost style**.

Under **Appearance**, adjust colour, opacity and fade distance. Set the distance to zero to disable fading. The name tag shows the recorded time and your estimated gap. Green means you're ahead and red means you're behind. The gap disappears when you move too far from the recorded path.

Open **Run** to export, rename or delete a recording. Deleting a ghost keeps the run in your CSV history. To compare splits against your own recording, see [The overlay](#the-overlay).

- After a checkpoint reset, the ghost returns at the current run time following a short setup delay. A partial ghost that already finished waits for a fresh attempt.
- Reload the map to apply a queued switch, or if the previous ghost could not be safely removed.
- **Keeping run files:** **Files > Run files to keep** defaults to all runs. You can keep just your PB and gold split runs, optionally with the most recent N attempts. Older eligible recordings go to the Recycle Bin. Imported ghosts are protected. Automatic removal pauses if Rings ++ cannot verify your CSV history.
- **Racing someone else:** use **Import ghost**, or put a `.rlghost` file in `<BakkesMod data folder>/ringspp/inbox` and click **Refresh runs**. Imported recordings are for playback only and never count as your PB.
- **Sharing your run:** **Export** asks for confirmation and saves a copy under `<BakkesMod data folder>/ringspp/exports`. You decide whether to send it to anyone. A run file can include the recorded player name, preset name, item instance IDs, date, time, map, inputs and movement. Renaming a run in the list is local only and leaves the original details in the export. Choose the recording name before playing and check your preset before sharing.

## The overlay

- Map name, deaths and run time.
- Two labelled splits, green when you are ahead and red when behind:
  - The **level split** compares your time on this level with the same level in the reference run.
  - The **cumulative split** compares your total time with the reference run at the same point.
- Choose **Splits compare against** in F2. The default is your PB run. Gold splits compare each level with your fastest eligible time on that level and keep the cumulative comparison against your PB.
- Choose **The ghost being raced** to compare both times with your selected recording. The comparison continues after the ghost finishes. A partial recording shows no split on levels it never cleared. When racing is off, no ghost is loaded or the ghost is imported, splits use your PB.
- While you play, a split shows in red as soon as you fall behind. After a clear, the final splits keep their original labels for four seconds before live comparisons resume.
- Your PB time. The PB is your fastest completed run on that map that is not excluded by a threshold.

Either split line can be hidden. The overlay's position and size are set in the settings window, and it can be turned off.

## Speed and boost

Every level and every run also gets:

- **Supersonic %**, from the game's own supersonic state (the same as the trail you see).
- **Boost held %** (the boost button held) and **boost active %** (held and actually boosting, which is lower only when you run out of boost or the map limits it).
- **Average speed** in uu/s and km/h.
- **Airborne %**, the share of the time with no wheel on any surface, to read the others in context.

All of them count the ground and walls as well as the air. They are measured over active time only: pauses, the respawn after a death and the moment the car stands still after it do not count, so deaths do not drag the average speed down. Run values are weighted by time across levels.

## Your data

The CSV files go into one folder, chosen in the settings window (by default `<BakkesMod data folder>/ringspp`). The files stay on your PC, or wherever you put the folder, for example a synced drive. **The plugin sends nothing anywhere.**

| File | What it holds |
|---|---|
| `levels.csv` | One row per level cleared: level time, run time, deaths, air roll, speed and boost. Only ever added to. |
| `run_ends.csv` | One row per run that ended while the game was running, with how it ended (completed, reload, timer stopped). |
| `runs.csv` | One row per run, rebuilt from the files above after every level. Safe to open in a spreadsheet: it is written to a temporary file and then swapped in. |
| `imported_runs.csv` | Your runs from before the plugin, if you add any (see below). The plugin never writes to it after creating it. |

Rows are written as each level is cleared, so a run cut short still has its levels. A crash, a blocked data folder or an unfinished write can still leave gaps.

If another program (for example a spreadsheet) locks a CSV, Rings ++ keeps the rows waiting and retries. Close the program and the rows are written. The F6 console reports rows that are waiting. If the folder cannot be used when the game starts, Rings ++ still records attempts and queues their rows in `csv-startup-pending.json` in the plugin data folder. Restore access to the CSV folder and restart Rocket League. Check F6 for any rows that could not be saved.

Changing the folder waits for the current run and any waiting rows. Your files are copied to the new folder if it has none of its own; the old folder keeps its copy. If the two folders hold conflicting histories, the switch may not go ahead.

### Runs from before the plugin

Add rows to `imported_runs.csv` with this header:

```
date,map,mode,total_time,deaths,completed,levels_reached,air_roll_label,notes
2026-11-18,Speed Rings 3,Default,4:10,,1,,Constant left,first run under 4:15
```

- `date` as YYYY-MM-DD, `map` as in the table above, `total_time` as `m:ss`, `m:ss.mmm` or seconds.
- `deaths`, `levels_reached`, `air_roll_label` and `notes` can be left empty. `completed` is 1 unless you put 0.

Then press **Files > Rebuild runs.csv now** and check F6 for the result. Imported spreadsheet times count for your PB. They have no level times, so the overlay's splits compare with your fastest logged run, and it says so.

## Air roll

The plugin measures what share of your time in the air you held air roll left, and air roll right. Time on the ground and paused time do not count. Each level and run gets both percentages, and each run gets a label: `Constant left` or `Constant right` when one direction is held for at least 80% of the air time (adjustable under **Files > Air roll**), otherwise `Not constant`. Constant air roll runs are only really comparable with each other, which is what the label is for.

## Thresholds

For each map you can set a maximum number of deaths, a maximum time and a minimum level reached. A run that breaks a limit is marked `excluded` in `runs.csv` with the reason, and does not count as a PB. Nothing is deleted, and changing a limit checks all past runs again.

## Map detection

Rings ++ counts variables and objects in the map's Kismet logic to identify it. This fingerprint can identify maps that share a filename, but cannot confirm the exact map version.

If an update changes the fingerprint, the plugin falls back to the map's name. Maps swapped over Underpass all report `Labs_Underpass_P`. If your swap script writes the real map name to a text file, set its path under **Maps > Map detection**.

Map definitions live in `<BakkesMod data folder>/ringspp/map_profiles.json`, which is created on first load. It is read when the plugin loads, so restart the game after editing it. If the file cannot be read, it is kept as it is and run files are not removed until it loads again.

Want another rings map supported? Open an issue with the map's name and workshop link (see [Feedback](#feedback)).

## Console commands

Everything is in the settings window. These are the same settings, for the F6 console or a bind:

| Command | What it does |
|---|---|
| `ringspp_logging 0` | Stops logging without turning the plugin off. |
| `ringspp_overlay 0` | Hides the overlay. |
| `ringspp_overlay_level_split 0` | Hides the level split line. |
| `ringspp_overlay_total_split 0` | Hides the cumulative split (the run time stays). |
| `ringspp_split_compare 1` | What the splits compare against: 0 the PB run (default), 1 gold splits for the level split, 2 the ghost being raced (the PB run when no ghost is loaded). |
| `ringspp_record 0` | Stops recording run files. |

## Feedback

This is a beta, so reports are very welcome. Please open an issue on [GitHub](https://github.com/samuelkassi/ringspp/issues), or message me on Reddit ([u/DesignerAfraid4134](https://www.reddit.com/user/DesignerAfraid4134)) or Discord (`samuelkassi`). Most useful:

- **Timing:** a run or level time that looks wrong against the map's own timer or your own timing, with the map, the level and roughly what happened (death, reset, pause).
- **Maps:** a supported map that is not detected, how you loaded it, and any other rings map you would like supported.
- **Ghosts:** a ghost that does not appear, disappears, or drifts from where the run went.
- **Crashes and freezes:** what you were doing, and the lines starting with `Rings ++` from `bakkesmod.log` around that time.
- **Anything confusing** in the overlay, the settings or the CSV files.

Before you attach a log, a screenshot or a run file, check it for things you would rather not share: logs and screenshots can show folder paths that include your Windows user name, and run files hold the details listed under [Racing a ghost](#racing-a-ghost).

## Building from source

You need Windows, BakkesMod, and Visual Studio with the C++ desktop tools (the project uses the v145 toolset) and a Windows 11 SDK.

From the project root in PowerShell, build Release x64 with the SDK patcher disabled. The script uses `BAKKESMOD_SDK` if set, otherwise the installed SDK. The neutral rebuild temporarily maps a free drive letter and checks the DLL for embedded local paths.

```powershell
powershell -ExecutionPolicy Bypass -File tools\build.ps1 -Neutral
```

After a successful build, close Rocket League. The install script backs up the installed DLL, copies `plugins\ringspp.dll` and checks its build ID.

```powershell
powershell -ExecutionPolicy Bypass -File tools\install.ps1
```

Start Rocket League with BakkesMod. If needed, press F6 and run `plugin load ringspp`. Always close the game before replacing the DLL.

## Credits

The supported maps are made by their authors: Neon Heights Rings, Ice Rings and Medieval Rings by Lethamyr, and Speed Rings 3 by dmc. This plugin only reads them.

## Licence

MIT, see [LICENSE](LICENSE). Third-party code is listed in [THIRD_PARTY.md](THIRD_PARTY.md).

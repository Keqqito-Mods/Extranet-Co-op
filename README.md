# Extranet Co-op

Co-op for the entire **Mass Effect Legendary Edition** trilogy. Experience the remastered saga with up to two friends through Steam with almost zero setup.

> [!CAUTION]
> **Experimental. *PLEASE BACK UP YOUR SAVES.***
> This is an early test release. It has been played by real groups on two and three PCs and tested heavily with two copies of each game, but expect bugs, the odd crash, and parts of the campaigns nobody has tried yet.
>
> None of these are ready for a campaign playthrough, but you can drop into any existing ME1, 2, or 3 save to check it out and see how things are going.

## What it does

One player hosts their own save and plays Shepard. Up to two friends join, and each takes control of one of Shepard's squadmates and roams freely in hubs and missions.

## Features

- **Join over Steam or direct IP**, with an optional session password. Every player needs the same mod version and the same DLC; mismatches are refused or warned about when joining.
- **Saves & loads follow the host.** The host's save downloads and loads on your PC. Clients never save while connected.
- **Play as a squadmate.** Claim any squadmate the host has recruited, with that character's weapons, powers and camera. Swap to another one at any time, or hand the companion back to the AI and spectate while you step away.
- **Conversations with voting.** The host picks the replies, and everyone watches the conversation. While the dialogue wheel is up, other players vote with <kbd>1</kbd>–<kbd>6</kbd> or the gamepad. If the host waits out the 10 seconds, the majority's choice plays.
- **Shared cutscenes and story scenes.** When the story needs your squadmate, it's borrowed for the scene and handed back to you when the scene ends. Mission briefings pull everyone in.
- **Revive each other.** Revive any player with the squad's medi-gel. If everyone goes down, the game reloads like the base game.
- **Co-op squad menu** (<kbd>K</kbd> by default). Rank up your squadmate's talents, change weapons and mods, and change outfits. This includes some extra depth, like being able to teach yourself almost any power in the game as a squadmate.
- **Fully functional hubs.** Explore the Citadel, go shopping, have a drink at the bar, gamble some credits, and more.
- **Totally cursed vehicle gameplay.** Man the turret on the Mako while the host drives in ME1, and each player gets their own Hammerhead in ME2.
- **The Galaxy Map.** Any player can open the galaxy map, one pilot at a time, and explore on their own map. Landing or starting a mission asks the host.
- **Gamepad support** for votes, the host's prompts and the squad menu, alongside the keyboard.
- **In-game overlay** (<kbd>F11</kbd> / <kbd>Insert</kbd>): hosting and joining, settings (such as rebindable mod keys), player list, text chat, ping, connection stats and a one-click log bundle for bug reports.

## State of each game

| Game | Status |
|------|--------|
| **ME1** | Still deep in the bugfixing/development cycle. Feel free to take a look at the mod, but no feedback is needed at this time. |
| **ME2** | Still deep in the bugfixing/development cycle. Feel free to take a look at the mod, but no feedback is needed at this time. |
| **ME3** | **Please provide feedback, logs & screenshots!** This game is largely playable with friends, but absolutely nothing is perfect. |

## Installation

* **Want to build it yourself?:** see [BUILDING.txt](BUILDING.txt).

  


### Before you start

- You need **Mass Effect Legendary Edition** from Steam or the EA app.
- Each game you want to play needs the **ASI loader** from [ME3Tweaks Mod Manager](https://me3tweaks.com/modmanager/). In Mod Manager, open the **ASI Manager**, pick the game and install the ASI loader. Repeat for each game you plan to play.
- Everyone in a session must run the same version of the mod, with the same DLC and mods installed.

### Installing

1. Download the Extranet Co-op zip from the releases page and unzip it anywhere, but **not** inside your game folder.
2. Double-click **`Install Extranet Co-op.exe`**. A console window opens.
   - The installer finds your game folder by itself. If it can't, an Explorer window will open: choose the **Mass Effect Legendary Edition** folder (the one that holds `Game\ME1`, `Game\ME2` and `Game\ME3`).
   - Windows may warn that the file comes from the internet. Click **More info**, then **Run anyway**.
3. For each game, the installer:
   - Warns you if the loader is missing;
   - Copies the mod into `Game\ME<n>\Binaries\Win64\ASI`, keeping the previous version as a `.asi.bak` file;
   - Builds the squad menu's pictures from your own game files. This takes about two minutes the first time.
4. When it says **`Installed: ...`**, press any key to close the window.
5. Start the game!

### Updating

Download the new version and run its installer the same way. It replaces the old files and keeps a backup of the previous version.

### Uninstalling

In `Game\ME<n>\Binaries\Win64\ASI`, delete `ExtranetCoop_ME<n>.asi` and `steam_api64.dll`. Delete any `.asi.bak` backups there too. For now, the mod runs out of an ASI file rather than a more permanently installed DLC mod.

### If something goes wrong

- **"has no ASI loader"**: install the ASI loader for that game (see above), then run the installer again.
- **"is running. Close it and run the installer again"**: close the game, then run the installer again.
- **"No folder chosen: nothing was installed"**: run it again and pick the Mass Effect Legendary Edition folder.
- **Installing by hand:** each game's folder in the zip has an `INSTALL.txt` with the steps.
- The installer writes `install.log` next to itself. Attach it to any install problem you report.

## Playing

**Host:** Get past the "press any key" intro screen, open the overlay, and choose **Host game**. If Steam play is enabled, your friend can join you at this point and you can load a save. For internet play without Steam, forward the game's UDP port (`7777` for ME3).

> [!TIP]
> I would not do this, but if you decide to start a new game, be warned: the co-op player will do a considerable amount of watching.

**Players:** Accept the host's Steam invite, or join by IP from the overlay. The host's save loads by itself; then claim a squadmate.

### Keys

| Key | Action |
|-----|--------|
| <kbd>F11</kbd> / <kbd>Insert</kbd> | Overlay |
| <kbd>1</kbd>–<kbd>4</kbd> | Co-op powers |
| <kbd>K</kbd> | Squad menu |
| <kbd>1</kbd>–<kbd>6</kbd> | Vote |
| <kbd>F7</kbd> / <kbd>F8</kbd> | Host accept / decline |
| <kbd>Enter</kbd> | Chat |

## Reporting problems

If you do not want to follow the proper directions to submit logs, please just enjoy checking it out with your friends. I suspect this will quickly generate more feedback than I can handle, so **quality is important!**

<details>
<summary><b>Things that are NOT currently worth reporting</b></summary>

- Anything from ME1 or ME2 as of today, 12/8/2026.
- Anything cutscene related: jitters, missing actor, late actor, no vehicles, etc.
- Shepard lost his talents & I had to spend my points again.
- I skipped dialogue really quickly and soft-locked my friend.
- Anything listed in the release notes as known issues.
</details>

Note the time of anything worth reporting. Take screenshots or small videos/GIFs when appropriate and send them as well. If other players were in the session, their logs from the same folder on their PCs help a lot. Please name each file or folder by player, for example `Host`, `Player 2`.

### 📋 [Extranet Co-op Feedback form](https://forms.gle/QbHXkov6DiEMePpb7)

Use this Google Form to streamline explaining your issue and uploading any reference files like logs, screenshots and saves.

## Credits

- **ME3Tweaks / Mgamerz** for Mod Manager's ASI loader.
- **Anthropic's Claude.** Controversial to some, but whatever; it would not be possible otherwise.

* **Third-party code:** [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt). MinHook, ENet and Dear ImGui are git
  submodules (`git clone --recurse-submodules`).

Mass Effect is a trademark of EA International (Studio and Publishing) Ltd. This mod is not made, endorsed or
supported by BioWare or Electronic Arts. It contains no game files.

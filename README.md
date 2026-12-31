<p align="center"><b>English</b> | <a href="README.zh-CN.md">简体中文</a></p>

<p align="center">
  <img src="assets/readme/hero.webp" alt="WTFML · Wonderful Tremendous Fantastic Minecraft Launcher" width="100%">
</p>

<p align="center">An elegant, easy-to-use, all-in-one, modern Minecraft launcher.</p>

<p align="center">
  <a href="https://github.com/Hyperlands/WTFML/releases/latest"><img src="assets/readme/download-en.svg" alt="Download" height="48"></a>
</p>

<p align="center"><sub>A single file — download and run, nothing to install. Available for Windows x64 and Linux x86_64 (AppImage).</sub></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0-blue" alt="License: GPL-3.0"></a>
  <a href="https://hyperlands.github.io/wtfml/en/"><img src="https://img.shields.io/badge/Website-hyperlands.github.io%2Fwtfml-6C68BC" alt="Website"></a>
  <a href="https://discord.gg/FUWDcnDGVp"><img src="https://img.shields.io/badge/Discord-5865F2?logo=discord&amp;logoColor=white" alt="Discord"></a>
  <a href="https://x.com/WTFML_mc"><img src="https://img.shields.io/badge/@WTFML__mc-000000?logo=x&amp;logoColor=white" alt="X: @WTFML_mc"></a>
  <a href="https://www.youtube.com/@WTFML-mc"><img src="https://img.shields.io/badge/YouTube-FF0000?logo=youtube&amp;logoColor=white" alt="YouTube"></a>
  <a href="https://qm.qq.com/q/s9nXqNlyeI"><img src="https://img.shields.io/badge/QQ-12B7F5?logo=qq&logoColor=white" alt="QQ"></a>
</p>

<br>

## <img src="assets/readme/h-home-en.svg" alt="Home" height="40">

<p align="center">
  <img src="assets/readme/shot-home-en.webp" alt="Home page: greeting, quote of the day, current instance and Play button" width="100%">
</p>

## <img src="assets/readme/h-features-en.svg" alt="Features" height="40">

- **All in one** — Vanilla, Fabric, Quilt, Forge and NeoForge, plus Paper, Purpur and Spigot servers.
- **Accounts** — Microsoft, offline, or third-party accounts from a Yggdrasil authentication server such as LittleSkin; keep several and switch freely. Microsoft accounts can also change skins and capes.
- **Modpacks** — Import ZIP, mrpack, CurseForge or MultiMC / Prism instances; RAR and 7z too with 7-Zip.
- **Instances** — Group and favorite; mods, resource packs, shaders, data packs, worlds and servers in one place. Update mods one by one, or copy or move them to another instance.
- **Safe upgrades** — Mods and their dependencies are checked before you move to a new game version, as a copy or in place behind a verified full snapshot you can roll back to.
- **Fast downloads** — Concurrent, resumable, speed limit and proxy; existing files verified and reused. Mods can also be found by their Chinese names.
- **Java** — Finds installed Java and downloads missing versions from Temurin, Azul Zulu or GraalVM.
- **Servers** — Console, `server.properties` editor, whitelist / ops / bans, importing or creating worlds, backups. A server can keep running after you close the launcher, and its console comes back when you reopen it. Server packs of CurseForge modpacks install as a new server.
- **Multiplayer** — Create a room and share the invite code to play together; share a LAN world or a local server over a direct connection, with no port forwarding.
- **Toolbox** — Enchanting order, coordinates, beacons, brewing, banners, colored text, server ping and more.
- **Agent** — Connect an OpenAI-compatible model, local ones included, to read logs, diagnose crashes, and find and install mods. Every change is backed up first; three permission tiers, Ask every time, Auto-approve and Full access, decide which steps need your approval. You can paste or drop images and long text into the composer; the model service is your own.
- **HUD** — A compact window that is just an input bar: pick an instance, launch, or ask the agent. One sentence is enough for the agent to install a game and start it.
- **Looks** — Three scenic themes over frosted glass; your own background and accent color.

<details>
<summary><b>More screenshots</b></summary>

<br>

<table>
  <tr>
    <td width="50%"><img src="assets/readme/shot-library-en.webp" alt="Library page"><br><sub>Library — instances and groups</sub></td>
    <td width="50%"><img src="assets/readme/shot-download-en.webp" alt="Download page"><br><sub>Download — game versions and loaders</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="assets/readme/shot-multiplayer-en.webp" alt="Multiplayer page"><br><sub>Multiplayer — room, invite code and members</sub></td>
    <td width="50%"><img src="assets/readme/shot-settings-en.webp" alt="Settings page"><br><sub>Settings — changes save as you go</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="assets/readme/shot-toolbox-en.webp" alt="Toolbox"><br><sub>Toolbox — tools for play, plus game settings</sub></td>
    <td width="50%"><img src="assets/readme/shot-agent-en.webp" alt="Agent page"><br><sub>Agent — chat about the current instance</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="assets/readme/shot-hud-en.webp" alt="HUD: confirming an install by the agent"><br><sub>HUD — install and start a game in one sentence</sub></td>
    <td width="50%"><img src="assets/readme/shot-account-en.webp" alt="Accounts and skins page"><br><sub>Accounts — Microsoft, third-party and offline</sub></td>
  </tr>
  <tr>
    <td colspan="2"><img src="assets/readme/themes-en.webp" alt="The home page in all three themes"><br><sub>Themes — the same home page in all three</sub></td>
  </tr>
</table>

</details>

<details>
<summary><b>FAQ</b></summary>

<br>

**How do I run it on Linux?**

Download `WTFMinecraftLauncher-*.AppImage`, run `chmod +x WTFMinecraftLauncher-*.AppImage` and open it. Without FUSE, use `./WTFMinecraftLauncher-*.AppImage --appimage-extract-and-run`. The AppImage is built on Ubuntu 20.04. On Linux, missing Java versions are downloaded from Temurin.

**Where is my data stored?**

Game files stay in the game folder you selected (default: `.minecraft` next to the exe). The launcher keeps its logs, downloaded Java, skin cache, task history, download recovery records, instance groups and favorites, recent launches, and update ignore/pin records in `WTFML/` next to the exe; per-game presets, caches, backups and transaction records are in `<game folder>/versions/.wtfml/`. The full path list is in [docs/dev/DATA_PATHS.md](docs/dev/DATA_PATHS.md). The launcher's own settings and account list are in the registry under `HKCU\Software\WTFML`; sign-in tokens are encrypted with Windows DPAPI before they touch the disk. On Linux, the game folder defaults to `~/.local/share/WTFML/.minecraft`, the `WTFML/` data above is in `~/.local/share/WTFML/`, and settings and the account list are in `~/.config/WTFML/`; sign-in tokens are encrypted with a key kept in the system keyring, which must be available and unlocked.

**Where is the log?**

`WTFML/logs/wtfml.log` sits next to the launcher. Each start rotates the log and keeps up to 10 previous files. On Linux it is `~/.local/share/WTFML/logs/wtfml.log`. The game's own logs are in the instance's `logs/` folder.

**How do I clean up old backups and caches?**

Settings → Game → Launcher data → Clean up cache lists the space used by category and asks before deleting each one. "Clean up old backups automatically" is on by default and removes backups the launcher made itself after 7 days. World backups are left alone.

**Can I open two windows?**

One window per copy of the launcher and per game folder; opening the exe again brings up the window that is already open. To run two side by side, keep a second copy of the exe elsewhere and use a different game folder. On Linux all copies share `~/.local/share/WTFML`, so only one window runs per user.

**Where are agent conversations stored?**

`%LOCALAPPDATA%\WTFML\agent` is independent of the game folder. Enabling storage encryption uses Windows DPAPI for the current conversation body and new attachments. Titles and timestamps remain in plain text. Use **Storage and migration** to encrypt earlier attachments and recovery snapshots and optionally delete old logs. On Linux they are in `~/.local/share/WTFML/agent`, and encryption uses a key kept in the system keyring instead of DPAPI.

</details>

## <img src="assets/readme/h-contributing-en.svg" alt="Contributing" height="40">

Issues and pull requests are welcome. To report a problem, export the log from **Settings → Launcher data → Launcher log** and attach it to the issue. For a game crash, also attach the error report exported from the crash report. The developer docs are written in Chinese.

- Building, running and source layout: [docs/dev/BUILDING.md](docs/dev/BUILDING.md)
- Running the tests: [docs/dev/TESTING.md](docs/dev/TESTING.md)
- Release notes (Chinese and English) and Discord updates: [docs/dev/RELEASE_NOTES.md](docs/dev/RELEASE_NOTES.md)
- Documentation index: [docs/README.md](docs/README.md)
- Repository rules (layout, docs, commits): [AGENTS.md](AGENTS.md)

## <img src="assets/readme/h-contributors-en.svg" alt="Contributors" height="40">

<a href="https://github.com/Hyperlands/WTFML/graphs/contributors"><img src="https://contrib.rocks/image?repo=Hyperlands/WTFML" alt="Contributors"></a>

## <img src="assets/readme/h-license-en.svg" alt="License" height="40">

WTFML is released under the [GNU GPL v3](LICENSE). Dancing Script and LXGW WenKai, used in the interface, are under the SIL Open Font License. The theme landscapes come from Wikimedia Commons; authors and licenses are listed in [assets/scenes/README.md](assets/scenes/README.md).

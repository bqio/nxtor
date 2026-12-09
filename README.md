# nxtor

nxtor is a game catalog browser and BitTorrent v1 client for Nintendo Switch with a Borealis interface.

nxtor requires a user-supplied catalog. Install a local `nxtor.json` or point `settings.json` to a versioned catalog over HTTP or HTTPS. [Set up a catalog](CATALOG.md)

## Goal

Make the Nintendo Switch a single place to browse and download games. The open BitTorrent protocol lets users download directly on the console, with no PC required and no reliance on HTTP-only catalogs.

## Screenshots

<table>
  <tr>
    <td colspan="2">
      <strong>Catalog</strong><br />
      <a href="assets/screenshoots/2026120609550200-29D5E830A419B49F6C763C570AF4A01E.jpg"><img src="assets/screenshoots/2026120609550200-29D5E830A419B49F6C763C570AF4A01E.jpg" alt="nxtor catalog with a three-column cover grid, page indicator, and free microSD space" width="900" /></a><br />
      Browse covers in a three-column grid. The header shows the active filter, page number, and free space on the microSD card.
    </td>
  </tr>
  <tr>
    <td>
      <strong>Search</strong><br />
      <a href="assets/screenshoots/2026120609551800-29D5E830A419B49F6C763C570AF4A01E.jpg"><img src="assets/screenshoots/2026120609551800-29D5E830A419B49F6C763C570AF4A01E.jpg" alt="Six Zelda titles in the catalog search results" width="450" /></a><br />
      Search by title and browse matching games in the cover grid.
    </td>
    <td>
      <strong>Game details</strong><br />
      <a href="assets/screenshoots/2026120609552600-29D5E830A419B49F6C763C570AF4A01E.jpg"><img src="assets/screenshoots/2026120609552600-29D5E830A419B49F6C763C570AF4A01E.jpg" alt="Skyward Sword HD details with the cover gallery, description, and download button" width="450" /></a><br />
      Browse the cover and screenshots, read the description, check the download size, or add the game to your favorites.
    </td>
  </tr>
  <tr>
    <td>
      <strong>Downloads</strong><br />
      <a href="assets/screenshoots/2026120609572700-29D5E830A419B49F6C763C570AF4A01E.jpg"><img src="assets/screenshoots/2026120609572700-29D5E830A419B49F6C763C570AF4A01E.jpg" alt="Download queue showing an active transfer with speed, peers, and estimated time remaining" width="450" /></a><br />
      Follow transfer progress, speed, peer count, and estimated time remaining. Pause or remove items from the queue.
    </td>
    <td>
      <strong>Settings</strong><br />
      <a href="assets/screenshoots/2026120609550800-29D5E830A419B49F6C763C570AF4A01E.jpg"><img src="assets/screenshoots/2026120609550800-29D5E830A419B49F6C763C570AF4A01E.jpg" alt="Settings sidebar with General, BitTorrent, Maintenance, and About" width="450" /></a><br />
      Open the sidebar to adjust catalog and BitTorrent options or find maintenance tools.
    </td>
  </tr>
  <tr>
    <td>
      <strong>Torrent files</strong><br />
      <a href="assets/screenshoots/2026120909315300-33A4AD590D02E0B01C7CD8389178EC49.jpg"><img src="assets/screenshoots/2026120909315300-33A4AD590D02E0B01C7CD8389178EC49.jpg" alt="Torrent file list with NSZ packages for the Kero Blaster base game and update" width="450" /></a><br />
      Browse the downloaded files and select the package you want to install.
    </td>
    <td>
      <strong>Install package</strong><br />
      <a href="assets/screenshoots/2026120909320900-33A4AD590D02E0B01C7CD8389178EC49.jpg"><img src="assets/screenshoots/2026120909320900-33A4AD590D02E0B01C7CD8389178EC49.jpg" alt="Install dialog with microSD and NAND options and an estimate of the space needed" width="450" /></a><br />
      Choose microSD or internal storage and check the estimated space needed before installing.
    </td>
  </tr>
</table>

## Source layout

- `src/bittorrent/` implements the BitTorrent protocol, manages the download queue, imports magnet links, and writes downloaded files.
- `src/ui/` contains the Borealis interface, cover artwork, settings, and the installation dialog with storage selection and progress.
- `src/catalog/` loads and searches the catalog.
- `src/install/` parses NSP and NSZ packages, decompresses NCZ content, handles tickets, and installs content to microSD or internal storage.
- `src/platform/` handles threads, cancellation, and the Switch file system.
- `src/diagnostics/` handles application logging.

## Build

Install devkitA64, libnx, and the devkitPro tools. Run these commands from the repository root.

```bash
pacman -S --needed switch-curl switch-glfw switch-glm switch-libzstd deko3d uam
git clone https://github.com/natinusala/borealis.git build/borealis
git -C build/borealis checkout --detach 20e2d33b6c4ffce139ce304c503c04f5b94da920
MSYS2_ARG_CONV_EXCL='-D' make -j4
```

If you already have Borealis, run the final command to build nxtor. Copy `dist/nxtor/nxtor.nro` to `/switch/nxtor/` on the microSD card. To use a remote catalog, enter its URL under **− (Settings) → Catalog**. You can also copy a local `nxtor.json` or a preconfigured `settings.json` to the same folder. The build copies either JSON file to `dist/nxtor/` if you place it in the repository root before building. For HTTPS, nxtor uses the Switch's trusted certificates and accepts a custom bundle as `cacert.pem`.

**Application Mode is recommended** because it gives nxtor more memory for the catalog, images, and downloads. With default Atmosphère settings, hold **R** while launching an installed game from the HOME Menu. Keep holding **R** until the Homebrew Menu opens, then select **nxtor**.

If nxtor cannot find the local catalog, check that `nxtor.json` is in `/switch/nxtor/` on the microSD card, then press **X** on the error screen. For an HTTP catalog, check the connection and the `catalog.url` in `/switch/nxtor/settings.json`.

## Catalog and downloads

- Each catalog page shows up to 60 covers in three columns. Moving the focus up or down scrolls the grid. Covers load in the background as they come into view. Press **X** to search by title, **B** to clear the active search, **L / R** to change pages, **A** to open a game's details, or **−** to open settings. You can enter several search terms in any order.
- In the game details, press **L / R** to cycle through the cover and screenshots. **Download** adds the torrent to the queue and opens **Downloads**. Once the download finishes, **Install** opens its file list. New catalog downloads go to `/switch/nxtor/downloads/{infohash}/`.
- Press **Y** to open **Downloads**. Downloads run one at a time. Press **A** on a download to pause it, return it to the queue, or retry it after an error. nxtor saves the queue in `/switch/nxtor/` on the microSD card. On the next launch, unfinished active and queued downloads automatically resume from their saved pieces. Resume paused downloads manually.
- In **Downloads**, select a torrent and press **Y** to view its file paths and sizes once its metadata is available. The **Installed** label lists where the package's content is registered, such as **Installed (microSD)** or **Installed (NAND)**. Use **L / R** to change pages and **B** to return to the queue.
- Press **X** on a download and choose **Remove from queue** or **Remove and delete files**. nxtor stops an active download before removing it. To delete files for older downloads, nxtor uses the saved magnet metadata or the original `.torrent` file.

To install a downloaded NSP or NSZ, open the game and choose **Install**, or open the completed item in **Downloads** and press **Y**. Select a package with **A (Install)**, then choose microSD or the console's internal storage (NAND). The installer shows the estimated space needed and free space before you confirm. During installation, it shows progress, bytes written, and an estimated time remaining when enough progress has been measured.

In Application Mode, nxtor installs a base game, full game update, or DLC from an individual package. It uses the parent application ID to register updates and add-ons. A newer installed version takes precedence. For content that needs a ticket, nxtor reuses the console's existing ticket or submits the matching `.tik` and any accompanying `.cert` to the Switch ticket service. NSZ decompression writes directly to the selected storage. The downloaded package stays on microSD.

The BitTorrent engine supports HTTP(S) and UDP trackers, DHT, PEX, web seeds, and SHA-1 piece verification. nxtor caches magnet metadata in `/switch/nxtor/metadata`.

Download speeds depend on the torrent and your setup, including how many peers are sharing it, their upload speeds, your Switch's network connection, and the write speed of your microSD card.

During downloads, nxtor accepts incoming IPv4 TCP connections and reports its listening port to HTTP(S) and UDP trackers. It uses port 51413 by default. If that port is in use, the system picks an available one. In the log, `listen_port` records the actual port and `incoming` counts the incoming connections nxtor accepted.

## microSD format

Go to **− (Settings) → BitTorrent → microSD format** to choose how nxtor creates download files. The size threshold applies to each file in the torrent.

| Mode | How nxtor stores large files |
| --- | --- |
| **Auto (FAT32)** or **Auto (split)** | Both labels use the same policy. nxtor requests a Switch concatenation file for each new file larger than 4 GiB minus 1 byte. The Switch exposes its parts as a single file. |
| **FAT32** | Uses the same policy as **Auto**. Choose this to explicitly select split storage for large files. |
| **exFAT** | Creates regular files of any supported size. Select this if you know the card is formatted as exFAT and want large files stored directly. |

**Auto** is the default. nxtor checks whether the Switch supports exFAT. It shows **Auto (FAT32)** if the system reports that exFAT support is absent, and **Auto (split)** if support is present or the check is unavailable. The labels reflect this system check. Use **Auto** if you are unsure of the card's format.

nxtor saves the setting on the card and applies the selected mode when a download starts. A resumed download reuses the files it already created.

## Catalog format

nxtor saves the catalog sort field, sort order, and filter, along with the microSD mode, peer limit, idle timeout, and DHT and PEX settings, in `/switch/nxtor/settings.json` whenever they change. If the main settings file is corrupt, nxtor loads the previous version from `settings.json.bak`. It saves favorites, the search query, and the current page with the catalog state. Settings for existing downloads are saved with the queue.

In the game details, **Add to favorites** adds the game to your favorites and **Remove from favorites** removes it. nxtor saves favorites to the microSD card. In the catalog, press **ZL** to cycle through the **All games**, **Downloaded**, and **Favorites** filters.

nxtor caches catalog thumbnails and covers and screenshots from games you open in `/switch/nxtor/covers-v1/` on the microSD card. The cache holds up to 4 GiB. You can view cached images offline. To clear the cache, go to **− (Settings) → Maintenance → Clear image cache**.

After confirmation, **− (Settings) → Maintenance → Reset to default** stops downloads, deletes data in `/switch/nxtor/`, including downloaded files, and closes nxtor. The reset keeps `nxtor.nro`, `nxtor.json`, and `cacert.pem`.

`nxtor.json` contains an array of objects. An entry uses `title`, `magnetURI`, `poster`, `size` in bytes, `published_date` in Unix seconds, and a `screenshots` array. If an entry includes a `description` string, nxtor displays it in the game's details. nxtor loads covers and screenshots from HTTP(S) URLs as you browse.

## Performance benchmark

The benchmark runs a 256 MiB LAN transfer, a sequential microSD write with a final flush, and three 256 MiB BitTorrent transfers from the same synthetic local seed. Delayed writes serve as the reference before and after the experimental run. By default, the PC selects the experiment using the first run's time between pieces and time waiting for the writer. Each transfer reports its verified data rate, first block, first verified piece, 95% verified, and completion. The test removes its scratch files on a normal exit.

Open the Homebrew Menu in Application Mode and press **Y** to start Netloader. Replace `SWITCH_IP` and `PC_IP` with the console and computer's LAN addresses, then run these commands from the repository root.

```bash
nxlink -a SWITCH_IP -p nxtor-benchmark.nro --args "--benchmark PC_IP" dist/nxtor/nxtor.nro
python tools/run_benchmark.py PC_IP SWITCH_IP
```

The PC connects to the Switch for both the benchmark and the test seed. Start the Python command promptly after uploading the NRO. The benchmark listener waits up to 40 seconds.

Use `--peers 4 --variant eager --pause-resume` to compare early writes with four peers and check that a download paused with verified data waiting to be written resumes from its saved checkpoint.

Use `--check-write-policy` to run with one and four peers using the production write policy. The benchmark reports how many batches started immediately or with a batching window, grouped by the number of connected peers at the start of each batch.

## Crash diagnostics

nxtor writes its log to `/switch/nxtor/nxtor.log` on the microSD card. When the log reaches 256 KiB, nxtor moves it to `nxtor.previous.log` and starts a new file. The log records the launch mode, memory limit, catalog navigation, download events, and cover loading errors. After a crash, save both log files if present and note what was happening on screen. If nxtor exits abruptly, the log may end at the last event written.

## Credits

- Thanks to the Borealis contributors for the UI framework, licensed under Apache 2.0. [Borealis](https://github.com/natinusala/borealis)
- The startup sound is by marlonnnnnn and is licensed under CC0. [Computer Chimes - Program Start](https://freesound.org/people/marlonnnnnn/sounds/351878/)
- OpenAI's GPT-6.2 Sol assisted with the development of nxtor.

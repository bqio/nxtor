# Create your own nxtor catalog

## Create `nxtor.json`

Save the file as UTF-8. The catalog is a JSON array with one object per game. Separate the objects with commas. The maximum file size is 32 MiB.

```json
[
  {
    "title": "My Game",
    "magnetURI": "",
    "poster": "https://cdn.example.com/my-game/cover.jpg",
    "size": 52428800,
    "published_date": 1767225600,
    "screenshots": [
      "https://cdn.example.com/my-game/screenshot-01.jpg"
    ],
    "description": "A short description of the game."
  }
]
```

Replace the example URLs with your own and add an object for each game.

| Field | What to enter |
| --- | --- |
| `title` | The game title. This is the only required field. |
| `magnetURI` | A full BitTorrent v1 magnet link with an `xt=urn:btih:…` parameter. An empty string disables **Download**. |
| `poster` | A direct link to the cover image. An empty string shows **No Image**. |
| `size` | The torrent size in bytes. Use an integer, or `0` if the size is unknown. |
| `published_date` | The publication date in Unix seconds. Use `0` to hide the date. |
| `screenshots` | An array of direct screenshot URLs. Use `[]` for an empty gallery. |
| `description` | The text shown in the game details. Use `\n` for a line break inside the JSON string. |

## Host the images

- Use public HTTPS URLs that serve JPEG or PNG files directly. A resolution of `1280×720` or lower is usually enough for covers and screenshots. nxtor accepts images up to 4 MiB, with up to 4,096 pixels on either side and 4,194,304 pixels total.
- **Choose a CDN with servers close to your players.** For a personal catalog, use the network your Switch connects to when comparing CDNs. Test how quickly the same set of covers loads from each CDN on that network. A nearby CDN server usually reduces load times. [How CDNs work](https://developers.cloudflare.com/reference-architecture/architectures/cdn/)
- To load images over HTTPS, place `cacert.pem` in `/switch/nxtor/` on the microSD card. Download the root certificate bundle from curl. [curl CA bundle](https://curl.se/docs/caextract.html)

## Install the catalog

1. Copy `nxtor.json` to `/switch/nxtor/` on the microSD card, next to `nxtor.nro`.
2. Launch nxtor on Nintendo Switch and open a game's details to check the cover, screenshots, and description.
3. After editing the catalog, replace the file on the microSD card and restart nxtor. If nxtor is already showing a catalog error, press **X** after replacing the file to try loading it again.

## Use a catalog over HTTP or HTTPS

Host a UTF-8 JSON object with a `version` and a `games` array. Use the same game fields as in the local catalog. The entire response can be up to 32 MiB.

```json
{
  "version": 1,
  "games": [
    { "title": "My Game" }
  ]
}
```

Put `/switch/nxtor/settings.json` on the microSD card with the following content. If you already have this file, add `url` and `refresh_seconds` to its `catalog` section.

```json
{
  "catalog": {
    "url": "https://example.com/nxtor.json",
    "refresh_seconds": 3600
  }
}
```

Set `refresh_seconds` to a positive integer in seconds. The default is `3600` (one hour). For HTTPS, put `cacert.pem` in `/switch/nxtor/` as described above. Restart nxtor after editing `settings.json`.

With a URL configured, nxtor downloads the catalog at launch and checks it again at the configured interval while the app is running. It opens a saved copy immediately when available. Increase the positive integer `version` whenever you publish changes. nxtor applies a download only when its version is higher than the saved version for that URL. If a check fails, nxtor keeps showing the last saved catalog and retries at the next interval. On the first download, you can also press **X** after an error to try again immediately.

To switch back to the local `nxtor.json`, remove `catalog.url` from `settings.json` and restart nxtor.

## Test on a Switch over the local network

1. Connect the PC and Switch to the same local network. Run the server from the repository root with Python 3, replacing `192.168.1.23` with your PC's LAN IPv4 address. On Windows, run `ipconfig` to find the address of the active network adapter.

   ```sh
   python tools/catalog_server.py 192.168.1.23
   ```

2. Copy the printed JSON to `/switch/nxtor/settings.json` on the Switch microSD card and launch nxtor. If that file already exists, update `url` and `refresh_seconds` in its `catalog` section. The first download should show **LAN Catalog Test**.
3. Edit the title in `tools/catalog.example.json`, save it with the same `version`, and wait one check interval. The Switch should keep the old title. Increase `version` and save again. The new title should appear on the next check, within about five seconds.

The server reads the file on every request. To serve your own versioned catalog, pass its path as the second argument. Use `--port` if you need a port other than `8080`.

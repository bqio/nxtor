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

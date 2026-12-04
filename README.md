# WASD Launcher

A free Windows launcher that keeps WebGPU and WebGL browser games on one start page and runs them with no tabs, no
address bar and graphics set up for games.

| Runs on | Download | Built on | Price |
| --- | --- | --- | --- |
| Windows 10 or 11, 64-bit | Under 1 MB, one `.exe`, no installer | WebView2, the Chromium engine that ships with Windows | Free and open source (MIT) |

![WASD Launcher: the bookmarks page in the dark and the light theme](screenshots/poster.webp)

It was made as a launcher for WebGPU and WebGL browser games. It also suits any site you want to start quickly as a
program of its own, including the ones a browser cannot install as an app.

## What it does

- **The whole window is the game.** No tabs and no address bar, only the game. F11 gives full screen, and F1 takes
  you back to your bookmarks.
- **One start page for all your games.** Bookmarks with covers, groups and search. Drag them into the order you
  like. The launcher finds a game's title and cover by itself.
- **Set up for games.** On a computer with two graphics cards the launcher asks Windows for the faster one, and
  Chromium's list of graphics cards it does not trust is ignored. The browser's background services are switched
  off. Add any Chromium flag you need, for example `--disable-gpu-vsync --disable-frame-rate-limit` to take the
  frame limit off.
- **Settings for each game.** Its own window size and place, the page it was left on, whether it goes to the tray or
  the taskbar when minimized, whether it keeps running there, and whether the site may switch to full screen by
  itself.
- **Notifications without a browser.** A site's notifications are shown over a full-screen game too and are kept in
  a list. Push messages arrive while the launcher runs, also from the tray. Messages sent while the launcher was
  closed arrive at its next start.
- **Portable.** Bookmarks, saves and logins are kept in a `data` folder next to the program. Nothing is mixed into a
  browser profile, and deleting the folder removes it all.

## How it differs from a browser

A game installed from a browser is a lone shortcut, and it runs with the flags and background services of that
browser. Here all your games share one start page. Each opens with graphics settings picked for games, and you can
change them in Settings, where Chromium flags go one per line.

The launcher tells sites that they run installed (`display-mode: standalone`). Games that support installation
behave as they do after it, the rest get the same window anyway, and any of them can have a shortcut of its own on
the desktop or in the Start menu.

A game minimized to the tray is paused, and its icon becomes the tray icon. A game that has to keep running, a
multiplayer one for example, can be set to.

## Install and remove

Download the archive from the latest release, unpack it anywhere and run `WASDLauncher.exe`. That is the whole
installation. On the first start the launcher offers a list of WebGPU games to begin with.

Updates take one click. When a newer version is out, a green button comes up in the title bar. Pressing it
downloads the release, puts the new files in place and starts the launcher again.

To remove the launcher, run `uninstall.bat` from its folder. It deletes the `data` folder with your bookmarks, saves
and logins, the shortcuts and registry entries the launcher made, and the program itself.

## Bookmarks

- **Add**: press the Add button and paste the address. The launcher finds the title and the cover.
- **Card menu** (the three dots on a card): open in a new window or in the system browser, copy the address, edit,
  update the cover, make a shortcut, clear data, delete.
- **Clear data**: tick Cache, Data or both. Data is the site's cookies, saves and logins. It belongs to the site, not
  to the bookmark, so it is cleared for every bookmark of that site. A site here is one address with its scheme and
  port: `a.example.com` and `b.example.com` are two sites. The file cache is shared by all sites and is cleared whole.
- **Edit**: title, address, group and the site's own settings. On an open site the same form is in the title bar
  menu and in the tray menu, as Bookmark settings.
  - "Window size and position": the window opens where it was the last time this site was open. When you go back to
    the bookmarks, it returns to the size and place it had there.
  - "Last page": the bookmark opens on the page it was left on.
  - "When minimized": the window goes to the tray, to the taskbar, or where Settings say.
  - "Keep running in the tray": without it a site in the tray is paused, as a page in a hidden tab is. With it the
    site keeps running.
  - "Block requests from the site": the site cannot switch to full screen by itself. Your F11 still works.
- **Groups**: the tabs above the bookmarks. Put a bookmark into a group in its Edit form, or drop its card on a tab.
  Drag a tab to change the order.
- **Export**: Settings, Bookmarks, Export saves the list as a `.json` file.
- **Import**: Settings, Import, then a `.json` file. Or paste a list, or the https address of a `.json` file, into
  the Add form. The launcher asks whether to add it to the present bookmarks or to replace them.

A list is an exported file or just `[{ "url": "https://...", "title": "...", "group": "..." }]`.

A site can offer itself or a list by a link (the launcher always asks before it changes anything):

```text
wasd://add?url=<address>[&title=<name>]       add one site
wasd://import?url=<https address of a list>   import a list
wasd://import?json=<the list itself>
```

Values are URL-encoded.

## Covers

The cover is the picture the page names as its own (`og:image`). A page without one gets a screenshot made by
Cloudflare's public Kitesurf service. That screenshot is replaced by a frame of the game itself, taken 45 seconds
after you open it. F9 makes the current frame the cover at any time.

## Settings

- **Notifications**: shown by the launcher, as Windows notifications, or only kept in the list. The bell on the
  start page has a Subscriptions tab: pick how each site's notifications are shown, switch a site off, or delete it.
- **Theme**: system, light or dark.
- **Windows**: start with Windows, start minimized, and minimize to tray (a bookmark can be set differently in its
  Edit form). Bookmarks can open in windows of their own, each with the site's icon on the taskbar. The main window
  can be minimized when one opens.
- **Check for updates**: the launcher looks at the releases of this repository. Switch it off, and the green update
  button never comes up.
- **Launch flags**: Chromium flags, one per line. Flags given on the command line are added to them:

```text
WASDLauncher.exe --disable-gpu-vsync --disable-frame-rate-limit
```

## Keys

| Key | Action |
| --- | --- |
| F1 | Back to your bookmarks |
| Alt+Left, Alt+Right | Back, forward |
| F5 | Reload |
| F9 | Use the current frame as the bookmark's cover |
| F11 | Full screen (hold Esc for a second to leave it) |
| F12 | DevTools |

The title bar has buttons for the same: home, back, forward and reload. Its three dots open a menu. On the start
page the menu has Settings. On a site it also has Copy address, Open in browser and Bookmark settings.

## Build

`build.bat` (MSVC from VS 2022, found through vswhere). Needs the WebView2 SDK in `sdk\pkg\` (NuGet package
Microsoft.Web.WebView2, unzipped).

## Push relay

Push subscriptions are made at Mozilla's push service. `relay\worker.js` is a spare relay (a Cloudflare Worker) used
only when that service cannot be reached. To run your own, deploy it and put its address into the constant `RELAY` in
`push.html` before building:

```text
relay\deploy.ps1 -Domain push.example.com -Token <Cloudflare API token>
```

## License

[MIT](LICENSE).

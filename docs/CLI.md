# Paginaut command line

`paginaut-cli` gives terminals, scripts and AI agents the same PDF engine as the desktop app, with no window.

## Installing

- **Windows:** the installer has a **Command line tool (paginaut-cli)** part. It's ticked by default, and you can
  untick it on the installer's parts page. It adds `paginaut-cli.exe` next to `paginaut.exe` and puts the install
  folder on your user PATH, so terminals opened after installing can find it. Updates keep your choice. The in-app
  updater never adds the tool to an install from before it existed: to get it there, run the installer yourself and
  leave the part ticked. On the installer's command line, `/CLI` includes the tool and `/NOCLI` leaves it out (for
  example `Paginaut_x.y.z_x64-setup.exe /S /NOCLI`). Uninstalling removes both the file and the PATH entry.
- **Linux (.deb):** installs `/usr/bin/paginaut-cli`.
- **Linux (AppImage):** run `./Paginaut_x.y.z_amd64.AppImage --cli <command> …`. Relative paths are read from the
  folder you run it in.

`paginaut --cli <command> …` (Windows: `paginaut.exe --cli …`) is the same thing. On Windows, `paginaut-cli.exe` is
there because `paginaut.exe` is a window program: Windows doesn't wait for it in a terminal, so the prompt would come
back before it finished. The launcher is a 200 KB console program that runs `paginaut.exe --cli`, passes your terminal
through, waits, and returns its exit code. It's built from `cli/` in the repository.

## Commands

```
paginaut-cli info <file>                       pages, size, title, author, protection
paginaut-cli text <file> [-o out.txt]          the text (printed in the terminal without -o)
paginaut-cli render <file> -o <folder|x.png>   pages as pictures  [--dpi 150] [--format png|jpg]
paginaut-cli merge a.pdf b.png c.epub -o out.pdf   [--no-bookmarks]
paginaut-cli pages <file> --pages 3,1-2 -o out.pdf  keep these pages, in this order
paginaut-cli split <file> -o <folder>          one file per page  [--every N] [--parts "1-3;4-9;10-"]
paginaut-cli rotate <file> --angle 90 -o out.pdf   [--pages]
paginaut-cli protect <file> -o out.pdf [--open-password P] [--owner-password P] [--deny print,copy,comment,pages,edit]
paginaut-cli unlock <file> --password P -o out.pdf
paginaut-cli read-only <file> -o out.pdf       opens with no password, can't be changed
paginaut-cli flatten <file> -o out.pdf         form entries become part of the page  [--annotations]
paginaut-cli compress <file> -o out.pdf        [--level 0|1|2]
paginaut-cli repair <file> -o out.pdf
paginaut-cli convert <file> -o out.<pdf|docx|xlsx|pptx|md|txt|png|jpg|tiff>   [--dpi for pictures]
```

Options:

- `--pages 1-3,5,8-`: which pages. 1 is the first page, `8-` means 8 to the end, and `last` is the last page. A
  range written backwards (`5-1`) gives those pages in reverse order. The default is all pages. Every command that
  reads one file takes it, except `info` and `split` (which has `--every` and `--parts`).
- `--password P`: the password that opens the file.
- `--json`: prints a single JSON object to standard output.
- `-o` / `--output`: where to write. An existing file there is replaced.

An option a command doesn't use is an error (exit 2), so a mistyped or misplaced option never goes unnoticed. So is an
option with nothing given for it (`--pages ""`, or `--parts "1-3;;5"`), except an empty `--password`.

`protect`, `unlock`, `compress` and `repair` take PDFs only. Convert other files first. Changing a protected file's
protection (`protect`, `unlock`, `read-only`) needs its permissions (owner) password as `--password`. A file that
only restricts printing or changes, with no open password, needs it too.

`render -o page.png` writes one page to that file (give `--pages` with one page). Any other `-o` is a folder for
numbered pictures. A page asked for twice gets a picture of its own each time (`report-002.png` and `report-002 (2).png`). `--dpi` is
36 to 1200 for `render` and 36 to 600 for `convert`.

`pages` can give a page more than once (`--pages 3,3,2`); each is then a page of its own, turned or changed apart.

`convert` uses Microsoft Office or LibreOffice when either is installed, the same way the app does. Without them,
it uses Paginaut's own writers.

## For scripts and AI agents

Run commands with `--json`. Every run prints exactly one JSON object on one line:

```json
{"ok":true,"command":"merge","output":"C:\\work\\out.pdf","pages":14,"bytes":140497}
{"ok":false,"error":"password","message":"report.pdf needs a password to open: add --password <password>"}
```

Exit codes:

| Code | Meaning                                       | `error` in JSON |
|------|-----------------------------------------------|-----------------|
| 0    | Done                                          |                 |
| 1    | Failed (missing file, damaged file, …)        | `failed`        |
| 2    | Wrong usage (unknown command, bad `--pages`) | `usage`         |
| 3    | A password is needed, or the one given is wrong | `password`    |

`--help --json` answers `{"ok":true,"help":"…"}`. With no command, `--json` gives a `usage` error. Key order in the
JSON isn't fixed.

Output paths in the JSON are always absolute. `text --json` puts the text in a `text` field. `render`, `split` and
`convert` list the files they wrote in `files`. `info --json` includes `allowed`, which shows what the file's
protection permits (`print`, `copy`, `comment`, `pages`, `edit`).

`pages` is how many pages the written file has. When a damaged file's pages couldn't all be read, `pagesLost` says how
many were left out (the terminal's text says so too). If a file being written over itself can't be replaced, that's exit 1,
and the message names the copy that was kept beside it.

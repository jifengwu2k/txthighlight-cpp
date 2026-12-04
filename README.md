# `txthighlight`

A tiny web app for annotating **UTF-8 text files** and **raster images** in the
browser, and attaching comment lists to text files, raster images, and
directories. It serves local files or files on an SSH server over SFTP.
Annotations and comments live beside their source files (or inside directories)
in typed JSON sidecars, or in memory under `--no-sidecar`.

- **Text:** select text to highlight it, attach or edit highlight notes, remove
  highlights, directly edit the text contents of files with no annotations, and
  maintain a list of file-level comments.
- **Images** (PNG, JPEG, WebP, GIF): rectangles, ellipses, line segments and
  freehand strokes with a chosen colour and width; popup notes; select, delete,
  modify, undo, redo, zoom and pan; plus image-level comments.
- **Directories:** browse, upload, create directories, and maintain a list of
  directory-level comments.
- **Files:** streamed downloads with HTTP Range support (resumable with
  `curl -C -`), and streamed multi-file uploads from any directory page. Large
  files are streamed from local disk or over SFTP.

The server implementation lives in `main.cpp` and inlines the pages from `assets/`.
Header-only C++ libraries are in `vendor/`. The image codecs and libssh are
system libraries. `./build.sh` calls the C++20 compiler directly.

## Build

```bash
./build.sh              # optimised build -> ./txthighlight
./build.sh --install    # build, then install to $PREFIX/bin or ~/.local/bin
./build.sh --debug      # -O0 -g with ASan/UBSan
./build.sh --clean      # remove the binary
```

### Dependencies

- A **C++20** compiler: GCC 14+, Clang 17+, or Apple Clang 15+. Set `CXX` to
  override the default `c++`.
- **pkg-config** and **libssh 0.11+**. This version uses the server's POSIX
  rename extension for atomic replacement over SFTP.
- Image codecs: **libpng**, **libjpeg**, **libwebp**, **giflib**.

```bash
# Debian / Ubuntu
sudo apt install pkg-config libssh-dev libpng-dev libjpeg-dev libwebp-dev libgif-dev
# macOS
brew install pkg-config libssh libpng jpeg-turbo webp giflib
# Fedora / RHEL
sudo dnf install pkgconf-pkg-config libssh-devel libpng-devel libjpeg-turbo-devel libwebp-devel giflib-devel
# Arch
sudo pacman -S pkgconf libssh libpng libjpeg-turbo libwebp giflib
# FreeBSD
sudo pkg install pkgconf libssh png jpeg-turbo webp giflib
# Termux
pkg install pkg-config libssh libpng libjpeg-turbo libwebp giflib
```

`./build.sh` is POSIX `sh` with unified flags on every Unix: `${CXX:-c++}
-std=c++20 -Wall -Wextra -Ivendor`, `-O2 -DNDEBUG` for release (or `-O0 -g
-fsanitize=address,undefined` for `--debug`), linking
`-pthread -lpng -ljpeg -lwebp -lgif` and the libssh flags from `pkg-config`. UUIDs come
from `stduuid`'s pure-C++ generator, so no system UUID library is needed.

## Usage

```bash
txthighlight                              # serve the current directory on port 8000
txthighlight notes.txt                    # open a UTF-8 text file
txthighlight diagram.png                  # open a raster image
txthighlight --host 0.0.0.0 --port 8080 ./docs
txthighlight --no-sidecar ./notes         # read sidecars, keep changes in memory
```

| Option | Meaning |
|---|---|
| `PATH` | Relative or absolute path to a file or directory on the local or SSH host (default: `.`). Relative paths start in the local working directory or the SSH login directory. |
| `--host HOST` | Interface to bind (default: `localhost`). |
| `--port PORT` | TCP port (default: `8000`). |
| `--no-sidecar` | Read existing sidecar `.json` files but never write them; new annotations and comments last for the server's lifetime. |

Open the printed URL. The directory listing has one **Open** link to each
original file; select its filename to open the annotation view.

### Serve files over SSH

```bash
txthighlight --ssh-host files.example.com --ssh-username alice \
  --ssh-ed25519-key "$HOME/.ssh/id_ed25519" project/notes
txthighlight --ssh-host files.example.com --ssh-username alice \
  --ssh-password "$SSH_PASSWORD" /srv/notes
txthighlight --ssh-host files.example.com --ssh-port 2222 \
  --ssh-rsa-key "$HOME/.ssh/id_rsa"
```

| Option | Meaning |
|---|---|
| `--ssh-host HOST` | SSH server to connect to. Selects SFTP storage. |
| `--ssh-port PORT` | SSH server port (default: `22`). |
| `--ssh-username USER` | SSH login username (default: local username). |
| `--ssh-password PASSWORD` | Authenticate with a password. |
| `--ssh-ed25519-key PATH` | Authenticate with an unencrypted Ed25519 private key. |
| `--ssh-rsa-key PATH` | Authenticate with an unencrypted RSA private key. |

With `--ssh-host`, supply exactly one of `--ssh-password`, `--ssh-ed25519-key`,
or `--ssh-rsa-key`. The connection accepts the server's host key without
consulting known-hosts files, and automatically reconnects if an SSH/SFTP
session is closed or reset. Omitting `PATH` serves the SSH login directory.
A single file opens its annotation view and its parent directory is served at
`/`.

Uploads, directory creation, and writable sidecars use the SSH account's
permissions. Replacing an existing file atomically requires a server that
supports POSIX rename over SFTP, such as OpenSSH or `sshserve-cpp`.

## Pages

Three HTML pages, each embedding **only** the API reference it needs:

| Page | Route | Documents |
|---|---|---|
| Directory listing | `/`, `/subdir/` | listing, file, upload, directory creation, `/api/comments`, and annotation-view routes |
| Text annotation | `/annotate?path=%2Fnotes.txt` | `/api/text`, `/api/annotations/text`, and `/api/comments` |
| Image annotation | `/annotate?path=%2Fphoto.png` | `/api/annotations/image` and `/api/comments` |

The page kind is chosen from the file's **content**, never its name.

### Image annotation UI

The image is shown with a vector overlay in **top-left image pixels** (`+x`
right, `+y` down — the OpenCV, `torchvision`, COCO and SVG convention), so
zooming never moves an annotation.

| Control | Behaviour |
|---|---|
| **Select** | Tap a shape or note within 9 CSS px of its outline to select it; drag to pan. |
| **Rectangle**, **Ellipse**, **Line**, **Freehand** | Drag to draw. Colour and width apply to all four. |
| **Note** | Tap a position, type the text, save. |
| **Zoom** `−` `+` **Fit** | Also pinch with two fingers; `Ctrl`+wheel on desktop. |
| **Modify** / **Delete** | Modify edits a selected note's text or position; Delete removes any selected object. |
| **Undo** / **Redo** | Every edit is a `POST`; ids are re-mapped when the server issues new ones. |

Selection is a soft halo plus a dashed collar drawn *underneath* the outline, so
the object keeps its own colour. A finished shape is drawn immediately and then
persisted, and the tool switches back to **Select** — one drag, one shape.

## REST API

**Conventions.** The base URL is the page's origin. Paths are relative to the
served root and URL-encoded in the `path` parameter (`/notes.txt` →
`%2Fnotes.txt`). A missing `path` means `/`. An HTTP path cannot contain a
`..` segment. Symlinks are followed, including links to destinations outside
the served root.

**Errors.** `{"error": "message"}` with `400` (bad JSON, action, field, or file
kind; unreadable sidecar; malformed multipart upload or upload filename),
`404` (missing path), `405` (MKCOL target already exists), `409` (MKCOL parent
is missing, or editing a text file that has annotations), `415` (nonempty MKCOL
body), `416` (unsatisfiable `Range`), or `500` (filesystem failure).

**Responses.** Every annotation `GET`/`POST` returns the whole sidecar document
as `{"kind": "text"|"image", "annotations": [...], "comments": [...]}`; every
`/api/comments` `GET`/`POST` returns `{"kind": "text"|"image"|"directory",
"comments": [...]}`. Ids are always generated by the server and never change,
except when a highlight is merged or split. An entry written by hand without an
`id` gets one on the first read, and that id is saved before it is returned, so
a later update or `remove_id` can always use it. Uploads answer `303 See Other`
with a `Location` back to the target directory.

### Directory listing

| Method | Endpoint | Purpose |
|---|---|---|
| `GET`, `HEAD` | `/`, `/subdir/` | HTML listing with annotation links, directory comments, and an Open link for each file. |
| `GET`, `HEAD` | `/notes.txt`, `/photo.png` | Stream the original file, unchanged. Supports Range requests. |
| `POST` | `/subdir/` | Upload files as `multipart/form-data`; each file part is streamed to disk. |
| `MKCOL` | `/subdir/new-folder/` | Create one directory. The parent must already exist. Sends `201 Created`. |
| `GET` | `/annotate?path=%2Fnotes.txt` | Annotation UI for that file. |
| `GET`, `POST` | `/api/comments?path=%2Fsubdir%2F` | Read or mutate comments on a directory, UTF-8 text file, or raster image. |

### Resumable downloads

Downloads are streamed from local or SSH storage with `Accept-Ranges: bytes`. A `Range`
request returns `206 Partial Content` and `Content-Range`; an unsatisfiable
range returns `416` with `Content-Range: bytes */<size>`.

```bash
curl -O 'http://127.0.0.1:8000/photo.png'                 # whole file
curl -O -C - 'http://127.0.0.1:8000/large.bin'            # resume
curl -H 'Range: bytes=0-1023' 'http://127.0.0.1:8000/large.bin'
curl -I 'http://127.0.0.1:8000/large.bin'                 # size and range support
```

### Uploads

`POST` to any directory with `multipart/form-data`. Filenames are reduced to a
single path component, so `filename="../../evil.txt"` cannot escape the
directory. Every part is written to a hidden temporary file as it arrives and
renamed into place when the part ends: a dropped upload never leaves a
truncated file behind, and concurrent listings hide partial uploads.

```bash
curl -X POST \
  -F 'file=@/path/to/photo.jpg' \
  -F 'file=@/path/to/document.pdf' \
  http://127.0.0.1:8000/subdir/
```

The directory page carries the same form with `<input type="file" multiple>`,
and redirects back to the refreshed listing after the upload.

### Create a directory

Send `MKCOL` with an empty body to the new directory path. A successful
response includes a `Location` header pointing to the new directory.

```bash
curl -i -X MKCOL 'http://127.0.0.1:8000/subdir/new-folder/'
```

### Text contents — `/api/text?path=%2Fnotes.txt`

Reads a UTF-8 text file as `{"kind": "text", "text": "..."}`, and atomically
replaces its contents when the file has no highlights (`annotations` is empty).
File permissions and file-level `comments` are preserved; if the file has any
highlights, `POST` answers `409 Conflict`.

```bash
curl 'http://127.0.0.1:8000/api/text?path=%2Fnotes.txt'

curl -X POST 'http://127.0.0.1:8000/api/text?path=%2Fnotes.txt' \
  -H 'Content-Type: application/json' \
  -d '{"text":"Updated file contents\n"}'
```

### Text annotations — `/api/annotations/text?path=%2Fnotes.txt`

```bash
curl 'http://127.0.0.1:8000/api/annotations/text?path=%2Fnotes.txt'
```

```json
{
  "kind": "text",
  "annotations": [
    { "id": "3d7278a2-…", "start": 0, "end": 10, "comment": "Keep this",
      "created_at": "2026-11-23T13:00:00Z", "updated_at": "2026-11-23T13:00:00Z" }
  ],
  "comments": [
    { "id": "9f1c2b3a-…", "text": "Overall note on this file",
      "created_at": "2026-12-02T12:00:00Z", "updated_at": "2026-12-02T12:00:00Z" }
  ]
}
```

`POST` takes `{"action": …}`:

| `action` | Fields | Effect |
|---|---|---|
| `add` | `start`, `end`, optional `comment` | Add a highlight. Overlapping and touching highlights merge; comments join with blank lines. |
| `remove_range` | `start`, `end` | Cut every highlight at this range; surviving pieces get new ids. |
| `update_comment` | `id`, `comment` | Replace one comment. |
| `remove_id` | `id` | Delete one highlight. |

```bash
curl -X POST 'http://127.0.0.1:8000/api/annotations/text?path=%2Fnotes.txt' \
  -H 'Content-Type: application/json' \
  -d '{"action":"add","start":0,"end":10,"comment":"Keep this"}'
```

`start` and `end` are half-open **character (codepoint) offsets** into the UTF-8
text — not bytes, not UTF-16 units.

### Image annotations — `/api/annotations/image?path=%2Fphoto.png`

```bash
curl 'http://127.0.0.1:8000/api/annotations/image?path=%2Fphoto.png'
```

```json
{
  "kind": "image",
  "annotations": [
    { "id": "a1b2c3d4-…", "type": "rectangle", "x": 120, "y": 80, "width": 240,
      "height": 160, "line_color": "#ff3b30", "line_width": 3,
      "created_at": "2026-11-23T13:00:00Z", "updated_at": "2026-11-23T13:00:00Z" },
    { "id": "e5f6a7b8-…", "type": "popup_note", "x": 300, "y": 150,
      "text": "Inspect this region",
      "created_at": "2026-11-23T13:01:00Z", "updated_at": "2026-11-23T13:01:00Z" }
  ],
  "comments": [
    { "id": "9f1c2b3a-…", "text": "Check exposure across the frame",
      "created_at": "2026-12-02T12:00:00Z", "updated_at": "2026-12-02T12:00:00Z" }
  ]
}
```

`POST` takes `{"action": …}`; entries are drawn in array order (later on top):

| `action` | Fields | Effect |
|---|---|---|
| `add_rectangle` | `x`, `y`, `width`, `height` | Rectangle; sizes must be positive. |
| `add_ellipse` | `cx`, `cy`, `rx`, `ry` | Ellipse; both radii positive. |
| `add_line_segment` | `x1`, `y1`, `x2`, `y2` | Segment; endpoints must differ. |
| `add_freehand` | `points` | At least two `{"x", "y"}` objects. |
| `add_popup_note` | `x`, `y`, `text` | Note anchored at the point. |
| `update_popup_note` | `id`, any of `text`, `x`, `y` | Modify a note; at least one field. |
| `remove_id` | `id` | Delete any shape or note. |

The four shape actions also require `line_color` (`#RRGGBB` or `#RRGGBBAA`) and
`line_width` (positive image pixels). All coordinates are non-negative finite
image pixels.

```bash
curl -X POST 'http://127.0.0.1:8000/api/annotations/image?path=%2Fphoto.png' \
  -H 'Content-Type: application/json' \
  -d '{"action":"add_rectangle","x":120,"y":80,"width":240,"height":160,
       "line_color":"#ff3b30","line_width":3}'

curl -X POST 'http://127.0.0.1:8000/api/annotations/image?path=%2Fphoto.png' \
  -H 'Content-Type: application/json' \
  -d '{"action":"add_popup_note","x":300,"y":150,"text":"Inspect this region"}'
```

### Comments — `/api/comments?path=%2Fnotes.txt`

Works uniformly for UTF-8 text files (`kind: "text"`), raster images
(`kind: "image"`), and directories (`kind: "directory"`). Comments have no text
span or pixel coordinates and stay in list order.

```bash
curl 'http://127.0.0.1:8000/api/comments?path=%2F'
```

```json
{
  "kind": "directory",
  "comments": [
    { "id": "9f1c2b3a-…", "text": "Review the files in this folder",
      "created_at": "2026-12-02T12:00:00Z", "updated_at": "2026-12-02T12:00:00Z" }
  ]
}
```

`POST` takes `{"action": …}`:

| `action` | Fields | Effect |
|---|---|---|
| `add` | `text` | Append a non-empty comment. |
| `update` | `id`, `text` | Modify one comment's text. |
| `remove_id` | `id` | Delete one comment. |

```bash
curl -X POST 'http://127.0.0.1:8000/api/comments?path=%2Fnotes.txt' \
  -H 'Content-Type: application/json' \
  -d '{"action":"add","text":"Overall note on this file"}'
```

## Data format

Each source file gets a sibling `<source>.json` holding its annotations and
comments, and each directory gets `<dir>/.txthighlight.json` holding its
comments.

- Written to a hidden sibling file and renamed atomically.
- Bound to the file name or stored inside the directory, so moving a directory keeps its sidecars together.
- A sidecar of the wrong `kind`, or with a malformed schema, fails with `400`.
- Hand-editable: an entry may leave `id` out, and the server adds one on the
  first read and saves it, so ids stay stable from then on. Existing
  `<source>.json` files without a `comments` key load with an empty comment
  list.
- `--no-sidecar` still reads these files, but never writes them: an existing
  sidecar seeds the in-memory state, and later changes last for the run only.

### In-memory representation

The C++ types mirror the JSON field-for-field, so payloads, sidecars and the
`--no-sidecar` memory state share one canonical shape. Shapes are distinct types
held in a `std::variant` — no enum-plus-switch:

```cpp
using ImageAnnotation = std::variant<
    RectangleAnnotation, EllipseAnnotation, LineSegmentAnnotation,
    FreehandAnnotation, PopupNoteAnnotation>;

struct TextAnnotationDocument {
    std::vector<TextAnnotation> annotations;
    std::vector<Comment> comments;
};  // serialises as {"kind": "text", "annotations": [...], "comments": [...]}

struct ImageAnnotationDocument {
    std::vector<ImageAnnotation> annotations;
    std::vector<Comment> comments;
};  // serialises as {"kind": "image", "annotations": [...], "comments": [...]}

struct DirectoryCommentDocument {
    std::vector<Comment> comments;
};  // serialises as {"kind": "directory", "comments": [...]}

using SidecarDocument = std::variant<
    TextAnnotationDocument, ImageAnnotationDocument, DirectoryCommentDocument>;
```

| Type | Fields besides `id`, `created_at`, `updated_at` |
|---|---|
| `Comment` | `text` |
| `TextAnnotation` | `start`, `end`, `comment` |
| `RectangleAnnotation` | `x`, `y`, `width`, `height`, `line_color`, `line_width` |
| `EllipseAnnotation` | `cx`, `cy`, `rx`, `ry`, `line_color`, `line_width` |
| `LineSegmentAnnotation` | `x1`, `y1`, `x2`, `y2`, `line_color`, `line_width` |
| `FreehandAnnotation` | `points`, `line_color`, `line_width` |
| `PopupNoteAnnotation` | `x`, `y`, `text` |

With `--no-sidecar`, `AppState` keeps a mutex-protected
`std::map<std::string, SidecarDocument>` for new annotations and comments. An
existing sidecar is loaded on first access; once a path has an in-memory
document, that document takes precedence over the sidecar. Nothing is written
back.

## Third-party packages

Vendored header-only C++, licences kept verbatim in `vendor/licenses/`:

| Package | Version | Licence | Used for |
|---|---|---|---|
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) | 0.67.0 | MIT | HTTP/1.1 server, routing, thread pool, byte ranges, streaming multipart |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.12.0 | MIT | JSON (`ordered_json`, field order preserved) |
| [CLI11](https://github.com/CLIUtils/CLI11) | 2.7.2 | BSD-3-Clause | Command line and `--help` |
| [stduuid](https://github.com/mariusbancila/stduuid) | 1.2.3 | MIT | UUID v4, pure C++ |
| [utfcpp](https://github.com/nemtrif/utfcpp) | 5.0.0 | Boost 1.0 | UTF-8 validation and codepoint offsets |

System libraries:

| Library | Licence | Used for | `apt` | `brew` |
|---|---|---|---|---|
| [libpng](http://www.libpng.org/pub/png/libpng.html) | libpng (zlib-like) | PNG validation | `libpng-dev` | `libpng` |
| [libjpeg-turbo](https://libjpeg-turbo.org/) | IJG / BSD-3-Clause / zlib | JPEG validation | `libjpeg-dev` | `jpeg-turbo` |
| [libwebp](https://developers.google.com/speed/webp) | BSD-3-Clause | WebP validation | `libwebp-dev` | `webp` |
| [giflib](https://giflib.sourceforge.net/) | MIT | GIF validation | `libgif-dev` | `giflib` |
| [libssh](https://www.libssh.org/) | LGPL-2.1-or-later | SSH authentication and SFTP storage | `libssh-dev` | `libssh` |

## Layout

```
main.cpp                     server, annotations, comments, and local/SFTP storage
assets/api_docs.hpp          page-scoped API reference sections and their CSS
assets/comments_section.hpp  shared comment list section, styles, and script
assets/directory_page.hpp    directory listing page
assets/text_page.hpp         UTF-8 text annotation page
assets/image_page.hpp        raster image annotation page
assets/error_page.hpp        "cannot annotate this file" page
build.sh                     POSIX sh build script
vendor/                      pinned header-only C++ packages
vendor/licenses/             their licence texts
```

`txthighlight` is the build output and is not committed.

## Licence

MIT, see [LICENSE](LICENSE). Vendored licences are in `vendor/licenses/`.

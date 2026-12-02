# Writing a plugin for mpainter

There are two kinds of plugin, and one DLL may be both:

- An **image reader** teaches mpainter to open another image format.
- An **archive reader** teaches mpainter to open another archive format, so that it can page through
  the images inside.

A plugin only reads. An image opened through a plugin is read-only in mpainter: the user can view it
and use "Export As", which writes one of mpainter's own formats (PNG, JPEG, BMP, TIFF, WebP).
Editing, rotating and saving are off. Images inside an archive are read-only as well.

- Interface: [`sdk/mpainter_plugin.h`](sdk/mpainter_plugin.h). It is plain C. Everything below is
  a summary of that header, and the header is the one to follow.
- Image reader example: [`jxl/`](jxl), the JPEG XL plugin that ships with mpainter (libjxl).
- [`dng/`](dng) is the other bundled image reader: DNG through the Adobe DNG SDK (source in
  `../third_party/dng_sdk`). Its `probe` reads the TIFF header and the first IFD, which is why
  version 2 of the interface hands `probe` the whole file. This product includes DNG technology
  under license by Adobe.
- Archive reader example: [`sevenzip/`](sevenzip), the bundled plugin for zip, 7z, rar and the tar
  family. It wraps 7-Zip's `7z.dll`: bit7z for opening and listing, 7z.dll's own interface for
  extracting (bit7z stops at the first entry that fails). mpainter has no archive format of its
  own: every archive it opens comes from a plugin, this one included.

## What a plugin is

- A 64-bit Windows DLL at `<mpainter folder>\plugins\<id>\<id>.dll`. `<id>` is the folder name.
  `mpainter.ini` refers to the plugin by it (`plugin=<id>|on`).
- DLLs that the plugin depends on can go in the same folder. mpainter loads the plugin with that
  folder in the DLL search path.
- An RCDATA resource named `MPAINTER_PLUGIN` holds the manifest (UTF-8 text). mpainter reads it
  without running the DLL, so it can list the plugin and check for conflicts before the user turns
  it on:

  ```
  api=3
  name=My Formats
  version=1.0.0
  format=My Format image|.myf;.myf2
  archive=My Archive|.mya
  ```

  Add one `format=` line per image format and one `archive=` line per archive format: a display
  name, `|`, then the extensions, separated by `;`. At least one line of either kind is needed.
  `archive=` lines need `api=3`. An image format's index is the position of its `format=` line,
  counting from 0.
- A DLL with `format=` lines exports `mpPluginGetFuncs`; a DLL with `archive=` lines exports
  `mpArchiveGetFuncs`. Each returns a table of functions.

## Rules for every plugin

- The functions may be called at the same time from several threads.
- Never let a C++ exception or `abort()` leave the plugin. On failure, return an error code and put
  a short English reason in the message field. The user sees that text as it is.
- Extensions that mpainter opens by itself (`.png`, `.jpg`, ...) are never given to a plugin.
  HEIC / HEIF (`.heic`, `.heif`, `.hif`) are the exception: mpainter leaves them to Windows, which
  needs extensions from Microsoft Store. A plugin with its own decoder may claim them, and files
  that start like a HEIF file are offered to plugins before Windows.
- Two enabled plugins may not claim the same extension, whether as an image or as an archive. The
  Plugins page asks the user to pick one. If the ini turns both on anyway, mpainter turns both off
  at the next start.

## Image readers

`mpPluginGetFuncs` returns three functions:

- `probe`: is this file mine? It gets the whole file (with `api=1`, only the first 64 bytes).
- `readSize`: width and height.
- `decode`: the pixels.

Rules:

- Output pixels are 8-bit B, G, R, A, with straight alpha (not premultiplied). Rows run top to
  bottom, and the stride is `width * 4`. Get the memory from `host->allocImage`, once per decode.
- Apply the orientation stored in the file. `readSize` must report the size after rotation.
- mpainter does no color management. If the format stores colors in another space, convert them
  to sRGB if you can. libjxl does this for lossy JPEG XL, for example.
- Only the first image (or frame) is shown.
- The functions get a read-only view of the whole file. Do not open the file yourself.
- `probe` runs for every file that does not start like a PNG, JPEG, WebP or BMP file, TIFF files
  included (DNG, for example, is a TIFF file inside). Keep it to a signature check and, if you need
  to, a few header fields. Check every offset against the size.

## Archive readers

mpainter opens the archive, lists the entries, picks the images, has the plugin write them into a
temp folder, and closes the archive. After that it reads the temp folder; the plugin is not
involved in showing the pages.

The plugin knows the container. mpainter decides the rest: which entries are images, their order,
the file names on disk, the size limit, free space, and what to tell the user.

`mpArchiveGetFuncs` returns six functions:

- `probe`: does this file look like mine? It gets the path and the first 4096 bytes. mpainter calls
  it only for files whose extension nobody claims, so it must be quick.
- `open`: open the archive file at a path, with an optional password and a scratch folder.
- `list`: report every file inside (path, unpacked size, whether it is encrypted).
- `extract`: write the entries mpainter asks for into a folder, under the file names mpainter
  gives, and report each one.
- `test`: unpack one entry and discard it. mpainter uses it to check a password.
- `close`.

Rules:

- The plugin gets a path and opens the file itself, read-only. Archives can be many gigabytes and
  can span several files.
- Keep going when one entry fails. Report it through `done` and write the others: one damaged page
  must not cost the user the rest of the book. In a solid archive the entries behind a damaged one
  may still come out (data that does not compress, such as JPEG and PNG, usually does): unpack the
  stream once, to its end, and report each entry as it comes out. Do not retry entries one by one.
- Passwords: return `MP_ARC_NEED_PASSWORD` or `MP_ARC_WRONG_PASSWORD` from `open` if the directory
  itself is encrypted. If only the data is encrypted, mark the entries `MP_ARC_ENTRY_ENCRYPTED`.
  When a wrong password just produces damaged data, report the damage; mpainter works out the rest.
- Call `host->progress` a few times per second during long work. It returns 0 when the user
  cancelled.
- Nested containers: mpainter looks one level deep. A `.tar.gz` is a tar inside a compressed
  stream, so the plugin undoes both layers. `open` gets a scratch folder for the inner file, and a
  limit on how much it may write there. mpainter deletes the folder afterwards.
- Do not write anywhere except the folder `extract` is given and the scratch folder.

## Building

Any compiler that makes an x64 DLL with C exports will do. The bundled plugins use MSVC with the
static CRT (`/MT`), so that they need only system DLLs. Their CMake targets are `mp_plugin_jxl`,
`mp_plugin_dng` and `mp_plugin_sevenzip` in the top-level `CMakeLists.txt`. To add the manifest,
put a `.rc` file like [`jxl/jxl.rc`](jxl/jxl.rc) next to your sources:

```
LANGUAGE 0, 0
MPAINTER_PLUGIN RCDATA "manifest.txt"
```

## Trying it

1. Copy the DLL to `plugins\<id>\<id>.dll` next to `mpainter.exe`.
2. Open Edit > Settings > Plugins. The new plugin is listed and starts disabled. If the manifest is
   wrong, the text under the list says why.
3. Tick it and restart mpainter. Its extensions now appear in the Open dialog. They are also added
   to "Open with mpainter" in the Explorer context menu, if that option is on.

If the plugin crashes mpainter, mpainter starts again with the plugin turned off and names the
plugin, the function and the file. Fix the crash, then tick the plugin again.

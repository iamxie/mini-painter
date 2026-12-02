/*
 * mpainter plugin interface (API version 3).
 *
 * There are two kinds of plugin, and one DLL may be both:
 *   - an image reader adds image formats that mpainter can open (part 1 below);
 *   - an archive reader adds archive formats: mpainter shows the images inside (part 2 below).
 *
 * An image opened through a plugin is read-only in mpainter (no editing, rotating or saving). "Export As"
 * writes a copy in one of mpainter's own formats (PNG, JPEG, BMP, TIFF, WebP). Images inside an archive are
 * read-only as well.
 *
 * Versions
 *   3: archive readers ("archive=" lines, mpArchiveGetFuncs). The image functions are the same as in
 *      version 2. mpainter 1.3 and later.
 *   2: probe() gets the whole file, and is also asked about files that start like a TIFF file (so a plugin
 *      can take formats built on TIFF, such as DNG). mpainter 1.2 and later.
 *   1: probe() gets at most the first MP_PLUGIN_PROBE_BYTES bytes. mpainter 1.1 and later still load
 *      version 1 plugins.
 *
 * Layout
 *   A plugin is a DLL at  <mpainter folder>\plugins\<id>\<id>.dll  . <id> is the folder name; it is how
 *   mpainter.ini refers to the plugin. DLLs the plugin itself depends on can sit in the same folder.
 *   New plugins start disabled: the user turns them on in Settings > Plugins, and changes take effect the
 *   next time mpainter starts.
 *
 * Manifest
 *   The DLL carries a UTF-8 text resource of type RCDATA named MPAINTER_PLUGIN. mpainter reads it without
 *   running any code in the DLL (to list plugins and check conflicts before the user has enabled them):
 *
 *       api=3
 *       name=JPEG XL
 *       version=1.0.0
 *       format=JPEG XL image|.jxl
 *       archive=TAR archive|.tar;.cbt
 *
 *   One "format=" line per image format and one "archive=" line per archive format (api 3 and later): a
 *   display name (English), "|", then the extensions (lowercase, with the dot, separated by ";"). At least
 *   one line of either kind is required. The image format index used in part 1 is the order of the
 *   "format=" lines, starting at 0.
 *   Extensions that mpainter reads by itself (.png, .jpg ...) are never given to a plugin. HEIC / HEIF
 *   (.heic, .heif, .hif) are the exception: mpainter leaves them to Windows (WIC), so a plugin with its own
 *   decoder may claim them, and files that start like a HEIF file are offered to plugins first. Two enabled
 *   plugins may not claim the same extension: mpainter turns both off and asks the user to pick one.
 *   mpainter has no archive format of its own: every archive it opens comes from a plugin.
 *
 * Entry points
 *   A DLL with "format=" lines exports  const MpPluginFuncs* mpPluginGetFuncs(uint32_t hostApiVersion)  and
 *   a DLL with "archive=" lines exports  const MpArchiveFuncs* mpArchiveGetFuncs(uint32_t hostApiVersion)
 *   (C linkage, see MP_PLUGIN_EXPORT). mpainter passes the "api=" value of the manifest. Return NULL if you
 *   cannot work with hostApiVersion; mpainter then reports the plugin as incompatible. The table must stay
 *   valid until the DLL is unloaded, and its apiVersion must equal hostApiVersion.
 *
 * Rules for all functions
 *   - mpainter may call them at the same time from several threads (the window, background pre-decoding,
 *     opening the next book in the background).
 *   - Do not throw C++ exceptions out of them, and do not call exit/abort. A crash inside a plugin crashes
 *     mpainter; on the next start mpainter tells the user which plugin it was and turns it off.
 */
#ifndef MPAINTER_PLUGIN_H
#define MPAINTER_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP_PLUGIN_API_VERSION 3u

/* Name of the RCDATA resource that holds the manifest, and of the exported entry points. */
#define MP_PLUGIN_MANIFEST_NAME "MPAINTER_PLUGIN"
#define MP_PLUGIN_ENTRY_NAME "mpPluginGetFuncs"
#define MP_ARCHIVE_ENTRY_NAME "mpArchiveGetFuncs"

/* ---------------------------------------------------------------------------------------------------------
 * Part 1: image readers
 *
 * The three functions get the file's bytes; they must not open the file themselves. The bytes are a
 * read-only memory-mapped view of the whole file: touch only what you need (probe and readSize should not
 * read the pixels).
 * ------------------------------------------------------------------------------------------------------ */

/* API version 1 only: probe() sees at most this many bytes from the start of the file. */
#define MP_PLUGIN_PROBE_BYTES 64u

/* Return codes of readSize() and decode(). */
#define MP_OK 0
#define MP_ERR_CORRUPT 1       /* not this format after all, or the data is damaged / truncated */
#define MP_ERR_UNSUPPORTED 2   /* valid file, but it uses something this plugin does not handle */
#define MP_ERR_OUT_OF_MEMORY 3 /* allocImage() returned NULL, or the plugin's own allocation failed */
#define MP_ERR_INTERNAL 4      /* anything else */

/* What mpainter gives decode(). */
typedef struct MpHost {
    void* context; /* pass back to allocImage */
    /* Allocates the output image: width * height pixels, 4 bytes each in the order B, G, R, A, rows top to
       bottom, stride = width * 4, alpha NOT premultiplied. Returns NULL when there is not enough memory
       (return MP_ERR_OUT_OF_MEMORY then). Call it at most once per decode(); mpainter owns the memory. */
    uint8_t* (*allocImage)(void* context, int32_t width, int32_t height);
} MpHost;

/* What decode() reports besides the pixels. mpainter zero-fills it before the call. */
typedef struct MpDecodeInfo {
    double dpiX, dpiY;  /* resolution stored in the file, pixels per inch; leave 0 if the file has none */
    char message[256];  /* on failure: a short English explanation, UTF-8, NUL-terminated. Shown to the user
                           untranslated so that bug reports carry it. */
} MpDecodeInfo;

typedef struct MpPluginFuncs {
    uint32_t apiVersion; /* the "api=" value mpainter passed to mpPluginGetFuncs */

    /* Is this one of the plugin's formats? data = the whole file (API version 1: at most the first
       MP_PLUGIN_PROBE_BYTES bytes). Return the format index (see Manifest) or -1. This is called for every
       file that does not start like a PNG, JPEG, WebP or BMP file (TIFF files included), so it must be fast:
       look at the signature and, if you have to, a few header fields. Check every offset against size. */
    int32_t (*probe)(const uint8_t* data, size_t size);

    /* Width and height in pixels, as decode() will produce them (after applying any orientation stored in
       the file). Should read only the header. */
    int32_t (*readSize)(int32_t format, const uint8_t* data, size_t size, int32_t* width, int32_t* height);

    /* Decode the first image in the file into memory from host->allocImage, with any orientation stored
       in the file already applied. */
    int32_t (*decode)(int32_t format, const uint8_t* data, size_t size, const MpHost* host, MpDecodeInfo* info);
} MpPluginFuncs;

typedef const MpPluginFuncs* (*MpPluginGetFuncs)(uint32_t hostApiVersion);

/* ---------------------------------------------------------------------------------------------------------
 * Part 2: archive readers (API version 3)
 *
 * How mpainter uses an archive: it opens it, lists the entries, picks the images, has the plugin write
 * those into a temp folder under file names mpainter chooses, and closes it. From then on mpainter reads
 * the temp folder; the plugin is not involved in showing the pages.
 *
 * Division of work
 *   The plugin knows the container: it tells mpainter what is inside and writes the entries it is asked for.
 *   mpainter decides everything else: which entries are images, their order, the names on disk, the size
 *   limit, whether there is enough free space, and what to tell the user.
 *
 * Unlike image readers, an archive reader gets the file's path and opens the file itself (read-only, and
 * let others read it: FILE_SHARE_READ). Archives can be many gigabytes and can span several files.
 * All strings are Windows wide strings (UTF-16, NUL-terminated) except the error message.
 *
 * Nested containers (.tar.gz and the like): mpainter looks one level deep. If your format is a compressed
 * stream around a container, undo both layers yourself: open() gets a scratch folder for that.
 * ------------------------------------------------------------------------------------------------------ */

/* probe() gets this many bytes from the start of the file (fewer if the file is shorter). */
#define MP_ARCHIVE_PROBE_BYTES 4096u

/* Result codes: returned by open / list / extract / test, and passed to done() for one entry. */
#define MP_ARC_OK 0
#define MP_ARC_NOT_ARCHIVE 1    /* open: not one of this plugin's formats, or it cannot be recognised */
#define MP_ARC_NEED_PASSWORD 2  /* encrypted, and no password was given */
#define MP_ARC_WRONG_PASSWORD 3 /* the plugin knows the password is wrong (if it only sees damaged data on an
                                   encrypted entry, report MP_ARC_DATA_ERROR or MP_ARC_CRC_ERROR instead:
                                   mpainter works out that the password is the likely reason) */
#define MP_ARC_DATA_ERROR 4     /* the compressed data is damaged */
#define MP_ARC_CRC_ERROR 5      /* the data unpacked, but its checksum does not match */
#define MP_ARC_HEADERS_ERROR 6  /* the archive's headers / directory are damaged */
#define MP_ARC_TRUNCATED 7      /* the file ends too early */
#define MP_ARC_UNSUPPORTED 8    /* valid archive, but it uses a method this plugin does not handle */
#define MP_ARC_CANCELLED 9      /* progress() returned 0 */
#define MP_ARC_TOO_LARGE 10     /* open: the temp files would exceed MpArchiveOpen::scratchLimit */
#define MP_ARC_OUT_OF_MEMORY 11
#define MP_ARC_SYSTEM 12        /* a Windows call failed; put GetLastError() in systemError */
#define MP_ARC_MISSING_FILE 13  /* a file the plugin itself needs is missing or cannot be loaded; name it in
                                   the message */
#define MP_ARC_INTERNAL 14      /* anything else; explain in the message */

/* MpArchiveEntry::flags */
#define MP_ARC_ENTRY_ENCRYPTED 1u /* needs the password to unpack */
/* MpArchiveInfo::flags */
#define MP_ARC_SOLID 1u /* entries are compressed together: unpacking one means unpacking those before it */

/* An open archive. The plugin defines the struct; mpainter only passes the pointer back. One MpArchive is
   used by one thread at a time, but several can be open at once (also on the same file). */
typedef struct MpArchive MpArchive;

/* One file inside the archive. Folders, links and other non-file entries are not reported. */
typedef struct MpArchiveEntry {
    const wchar_t* path; /* path inside the archive, parts separated by '/' or '\'; valid during the call */
    uint64_t size;       /* unpacked size in bytes (mpainter adds these up for the size limit and progress) */
    uint32_t flags;      /* MP_ARC_ENTRY_* */
} MpArchiveEntry;

/* Details of a failure. mpainter zero-fills it before each call. */
typedef struct MpArchiveError {
    uint32_t systemError; /* with MP_ARC_SYSTEM: the Windows error code */
    char message[256];    /* a short English explanation, UTF-8, NUL-terminated. Shown to the user untranslated
                             so that bug reports carry it. Leave empty when the code says it all. */
} MpArchiveError;

/* What mpainter gives the archive functions. Call these only on the thread that is inside the plugin
   function, and only until that function returns. */
typedef struct MpArchiveHost {
    void* context; /* pass back to the three functions */

    /* Progress of a long call, in any unit (bytes are typical); total may be 0 when unknown. Returns 0 when
       the user cancelled: stop as soon as you can and return MP_ARC_CANCELLED. Call it a few times per
       second during long work, also when you have nothing to report (done = total = 0), so that cancelling
       works. During extract() mpainter draws the bar from done / total as given. */
    int32_t (*progress)(void* context, uint64_t done, uint64_t total);

    /* list(): call once for every file in the archive. index is the plugin's own number for the entry; it
       identifies the entry in extract() and test() for as long as the archive stays open. */
    void (*entry)(void* context, uint32_t index, const MpArchiveEntry* entry);

    /* extract(): call once for every wanted entry, when it is completely written (MP_ARC_OK) or has failed
       (any other code; systemError as in MpArchiveError). An entry you never report counts as failed.
       Delete what you wrote of a failed entry if you can; mpainter deletes it too. */
    void (*done)(void* context, uint32_t index, int32_t result, uint32_t systemError);
} MpArchiveHost;

/* What open() gets. */
typedef struct MpArchiveOpen {
    const wchar_t* path;       /* the archive file */
    const wchar_t* password;   /* NULL or empty: none given */
    const wchar_t* scratchDir; /* a folder where the plugin may put temp files for as long as the archive is
                                  open, for example the inner container of a .tar.gz. It does not exist yet
                                  (its parent does): create it with CreateDirectoryW if you need it. mpainter
                                  deletes it after close(). NULL when mpainter only wants a quick look
                                  (checking a password): then report what you can see without temp files. */
    uint64_t scratchLimit;     /* do not write more than this many bytes into scratchDir (a small file can
                                  unpack to a huge one); return MP_ARC_TOO_LARGE instead */
} MpArchiveOpen;

/* What open() reports besides the handle. mpainter zero-fills it before the call. */
typedef struct MpArchiveInfo {
    uint32_t flags; /* MP_ARC_* archive flags */
} MpArchiveInfo;

/* One entry extract() must write: entry `index` goes to the file  destDir\fileName . fileName has no path
   separators; mpainter chooses it (the name inside the archive may not be a valid or unique file name). */
typedef struct MpArchiveWant {
    uint32_t index;
    const wchar_t* fileName;
} MpArchiveWant;

typedef struct MpArchiveFuncs {
    uint32_t apiVersion; /* the "api=" value mpainter passed to mpArchiveGetFuncs */

    /* Does this file look like one of the plugin's formats? Return nonzero for yes. mpainter calls this for
       files whose extension nobody claims (a .zip renamed to something else), also while it scans a folder,
       so it must be fast: decide from head (the first headSize bytes, at most MP_ARCHIVE_PROBE_BYTES). Open
       the file at path only if the signature is not at the start, and only for a small read. Files whose
       extension the plugin claimed in the manifest go straight to open(), without probe(). */
    int32_t (*probe)(const wchar_t* path, const uint8_t* head, size_t headSize);

    /* Open the archive. On MP_ARC_OK store the handle in *archive; mpainter will call close() on it. On any
       other result leave *archive NULL and clean up yourself.
       Passwords: if the directory cannot even be read without the password, return MP_ARC_NEED_PASSWORD
       (none given) or MP_ARC_WRONG_PASSWORD. If only the data is encrypted, open succeeds and the entries
       carry MP_ARC_ENTRY_ENCRYPTED. host->progress may be called (unpacking an outer layer can take long). */
    int32_t (*open)(const MpArchiveOpen* args, const MpArchiveHost* host, MpArchive** archive, MpArchiveInfo* info,
                    MpArchiveError* error);

    /* Report every file in the archive through host->entry. */
    int32_t (*list)(MpArchive* archive, const MpArchiveHost* host, MpArchiveError* error);

    /* Write the wanted entries into destDir (it exists) under the given file names, in any order, and report
       each one through host->done. Keep going after an entry fails: one damaged page must not cost the user
       the rest of the book. In a solid archive the entries behind a damaged one may or may not be lost with
       it: unpack the stream once, to its end, and report each entry as it comes out right or wrong. Do not
       try the entries one by one, which unpacks the same stream over and over. mpainter tells the user why
       pages are missing, from MP_ARC_SOLID. Return MP_ARC_OK when you got to the end, whether or not some
       entries failed; MP_ARC_CANCELLED after progress() returned 0; another code only when you had to give up
       on the whole call. In *error describe the first thing that went wrong (also when the result is
       MP_ARC_OK). */
    int32_t (*extract)(MpArchive* archive, const wchar_t* destDir, const MpArchiveWant* wants, size_t count,
                       const MpArchiveHost* host, MpArchiveError* error);

    /* Unpack one entry and throw the data away: MP_ARC_OK if it is intact. mpainter uses this to check a
       password before unpacking everything, so do not write to disk here. */
    int32_t (*test)(MpArchive* archive, uint32_t index, const MpArchiveHost* host, MpArchiveError* error);

    /* Close the archive and free the handle. Leave scratchDir to mpainter, but close your files in it. */
    void (*close)(MpArchive* archive);
} MpArchiveFuncs;

typedef const MpArchiveFuncs* (*MpArchiveGetFuncs)(uint32_t hostApiVersion);

#ifdef __cplusplus
#define MP_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define MP_PLUGIN_EXPORT __declspec(dllexport)
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MPAINTER_PLUGIN_H */

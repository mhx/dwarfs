<!--
SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
SPDX-License-Identifier: MIT
-->

# dwarfsextract(1) -- extract DwarFS image

## SYNOPSIS

`dwarfsextract` `-i` *image* [`-o` *dir*] [*options*...]  
`dwarfsextract` `-i` *image* -f *format* [`-o` *file*] [*options*...]

## DESCRIPTION

**dwarfsextract** allows you to extract a DwarFS image, either directly
into another archive file, or to a directory on disk.

To extract the filesystem image to a directory, you can use:

    dwarfsextract -i image.dwarfs -o output-directory

The output directory must exist.

You can also rewrite the contents of the filesystem image as another
archive type, for example, to write a tar archive, you can use:

    dwarfsextract -i image.dwarfs -o output.tar -f ustar

For a list of supported formats, see libarchive-formats(5).

If you want to compress the output archive, you can use a pipeline:

    dwarfsextract -i image.dwarfs -f ustar | gzip > output.tar.gz

You could also use this as an alternative way to extract the files
to disk:

    dwarfsextract -i image.dwarfs -f cpio | cpio -id

Make sure to check the [CAVEATS](#caveats) section below for common
pitfalls when extracting files to archive formats.

## OPTIONS

- `-i`, `--input=`*file*:
  Path to the source filesystem.

- `-o`, `--output=`*directory*|*file*:
  If no format is specified, this is the directory to which the contents
  of the filesystem should be extracted. If a format is specified, this
  is the name of the output archive. This option can be omitted, in which
  case the default is to extract the files to the current directory, or
  to write the archive data to stdout.

- `--pattern=`*glob-pattern*:
  If specified, only extract entries matching the pattern. Can be specified
  multiple times, in which case all files matching one or more patterns will
  be extracted. Can also be specified without `--pattern` for simplicity.
  If prefixed with `i:`, the glob pattern match will be case-insensitive
  using Unicode case folding, e.g. `i:**/*.txt` would match all `.txt`, `.TXT`
  and `.tXt` files. If you want the *actual* pattern to start with `i:`, you
  have to prefix the pattern with `:`, i.e. `:i:...`. The glob patterns support
  the wildcards `*` and `?`, character classes (`[avt]`), ranges (`[a-h]`),
  complementation (`[!a-h]`) and globstar (`**`). A `**/` at the start of the
  pattern or immediately after a `/` matches zero or more complete directory
  components. Wildcards and character classes operate on Unicode code points.

- `--skip-devices`:
  Do not extract device nodes. Extracting device nodes to disk requires
  elevated privileges. Similarly, some archive formats do not support device
  nodes at all. This option can be used to avoid errors if you only want to
  extract non-device files.

- `--skip-specials`:
  Do not extract special files (sockets, fifos). This can be useful
  when extracting to a filesystem or archive format that does not support
  special files.

- `--no-hardlinks`:
  Do not extract hardlinks. This can be useful when extracting to a filesystem
  that does not support hardlinks. When writing to an archive format, hardlink
  support is determined automatically, but this option can be used to disable
  hardlinks even if the archive format supports them.

- `-O`, `--image-offset=`*value*|`auto`:
  Specify the byte offset at which the filesystem is located in the image.
  Use `auto` to detect the offset automatically. This is also the default.
  This is only useful for images that have some header located before the
  actual filesystem data.

- `-f`, `--format=`*format*:
  The archive format to produce. If this is left empty or unspecified,
  files will be extracted to the output directory (or the current directory
  if no output directory is specified). For a full list of supported formats,
  see libarchive-formats(5). If an output file is specified, `--format=auto`
  can be used to automatically determine the format and filters from the
  file name. Make sure to check the [CAVEATS](#caveats) section below for
  common pitfalls when extracting files to archive formats.

- `--format-filters=`*filters*:
  Comma-separated list of libarchive filters to apply to the selected format.
  Filters will be selected based on the file name with `--format=auto`. It is
  not supported to use both `--format=auto` and `--format-filters`.

- `--format-options=`*options*:
  Comma-separated libarchive options for the specific output format/filters.
  The options are passed to libarchive. For a full list of options for each
  output format, see archive_write_set_options(3).

- `--continue-on-error`:
  Try to continue with extraction even when errors are encountered. This
  only applies to errors when reading from the file system image. Errors
  when writing file data will still be fatal. When extracting to disk,
  extraction also continues with a warning if the destination does not
  support certain links or special files, regardless of this option.
  If entries had to be skipped, the exit code will be nonzero.

- `--same-owner`:
  When extracting to disk on POSIX systems, try to restore the recorded user
  and group ownership. Default for the superuser.

- `--no-same-owner`:
  When extracting to disk on POSIX systems, do not attempt to restore the
  recorded user and group ownership. Default for regular users.

- `--same-permissions`:
  When extracting to disk on POSIX systems, restore the recorded permissions.
  Default for the superuser.

- `--no-same-permissions`:
  When extracting to disk on POSIX systems, apply the user's umask to
  permissions from the filesystem image. Default for regular users.

- `--disable-integrity-check`:
  This option disables all block integrity checks on the file system data.
  There is a non-zero chance that this allows further data to be read from
  corrupted file systems. However, there's also a non-zero chance that it
  will completely crash the program. So please don't use this unless you
  know what you're doing.

- `--stdout-progress`:
  Write progress percentage to stdout. Useful for piping to tools like
  `zenity`.

- `-n`, `--num-workers=`*value*:
  Number of worker threads used for extracting the filesystem.

- `--num-disk-writers=`*value*:
  When extracting to disk (instead of an archive), use this number of writer
  threads. Using multiple writers can improve throughput at the cost of higher
  CPU usage, in particular when extracting a large number of small files. With
  the default value of `1`, file creation order is deterministic. With more
  than one writer, file creation order is not guaranteed.

- `-s`, `--cache-size=`*value*:
  Size of the block cache, in bytes. You can append suffixes (`k`, `m`, `g`)
  to specify the size in KiB, MiB and GiB, respectively. Note that this is
  not the upper memory limit of the process, as there may be blocks in
  flight that are not stored in the cache. Also, each block that hasn't been
  fully decompressed yet will carry decompressor state along with it, which
  can use a significant amount of additional memory.

- `--source-os-hint=`*osname*:
  Provide a hint about the operating system that was used to create the source
  file system. This is used whenever the source of the file system image cannot
  be determined automatically and is needed to interpret the metadata correctly.
  Supported values are `linux`, `windows`, `macos` and `freebsd`.

- `--log-level=`*name*:
  Specify a logging level.

- `--log-with-context`:
  Enable logging context regardless of level. By default, context is enabled
  if the level is `verbose`, `debug` or `trace`.

- `--perfmon=`*name*[`,`*name*...]:
  Enable performance monitoring for the list of comma-separated components.
  This option is only available if the project was built with performance
  monitoring enabled. Available components include `filesystem_v2`,
  `metadata`, `inode_reader_v2`, and `block_cache`.

- `--perfmon-trace=`*file*:
  Write JSON trace data for all components enabled by `--perfmon` to this
  file when the process exits.

- `-h`, `--help`:
  Show program help, including option defaults.

- `--man`:
  If the project was built with support for built-in manual pages, this
  option will show the manual page. If supported by the terminal and a
  suitable pager (e.g. `less`) is found, the manual page is displayed
  in the pager.

## CAVEATS

### Building TAR archives

When building TAR archives, `dwarfsextract` will *always* store regular
files in "data order". This has both advantages and drawbacks. The advantage
is that the resulting tarball may compress much better than if the same
input files were stored using a regular `tar` binary, as "data order"
usually means that files are already grouped by similarity.

However, in order to store files in data order, `dwarfsextract` needs to
first store the directory structure before storing the regular files.
When GNU `tar` extracts such an archive, it may restore the attributes
of a directory before all of its contents have been extracted, as it
assumes that archive entries are grouped by directory. With restrictive
permissions, this means the directory may no longer be writable, causing
subsequent file extraction to fail. To work around this particular problem,
you can call GNU `tar` with `--delay-directory-restore` to delay the
restoration of directory attributes until after all files have been
extracted.

### Building ISO 9660 images

When building ISO 9660 images, `dwarfsextract` will use `libarchive`'s
defaults, which means both Rock Ridge and Joliet extensions are enabled.
This is usually a good thing, but 7-Zip, while being able to read both
extensions, will prefer Joliet over Rock Ridge. Since Joliet doesn't
support symbolic links, these will not be preserved when extracting
the ISO image with 7-Zip. If this rare use case is important to you,
you can use `--format-options '!joliet'` to disable the Joliet
extensions when creating the ISO image.

## ENVIRONMENT VARIABLES

See [dwarfs-env(7)](dwarfs-env.md) for environment variables that
influence the behavior of `dwarfsextract`.

## AUTHOR

Written by Marcus Holland-Moritz.

## COPYRIGHT

Copyright (C) Marcus Holland-Moritz.

## SEE ALSO

[mkdwarfs(1)](mkdwarfs.md), [dwarfs(1)](dwarfs.md), [dwarfsck(1)](dwarfsck.md), [dwarfs-format(5)](dwarfs-format.md), [dwarfs-env(7)](dwarfs-env.md), libarchive-formats(5)

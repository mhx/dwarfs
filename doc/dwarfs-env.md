<!--
SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
SPDX-License-Identifier: MIT
-->

# dwarfs-env(7) -- DwarFS Environment Variables

## DESCRIPTION

The DwarFS tools use the following environment variables to configure
certain aspects of their behavior.

### DWARFS\_IOLAYER\_OPTS

The `DWARFS_IOLAYER_OPTS` environment variable can be used to configure
certain aspects of the I/O layer used by all DwarFS tools. The value
consists of a comma-separated list of key-value pairs (or just keys for
boolean options). The following options are supported:

- `max_eager_map_size=`*value*:
  The maximum size of a file that will be eagerly mapped into memory
  when opened. Larger files will be accessed using on-demand mappings.
  This is mostly relevant for 32-bit systems, where the address space
  is limited. *value* can be either `unlimited`, a size in bytes, or
  an integer value with a suffix of `k`, `m`, or `g` to indicate
  kibibytes, mebibytes, or gibibytes, respectively. The default is
  1 TiB on 64-bit systems and 32 MiB on 32-bit systems.

- `max_eager_read_size=`*value*:
  Files with a logical size of at most this value are eagerly read in
  full into an owned memory buffer when opened, regardless of `open_mode`
  or `max_eager_map_size`. Larger files use the configured I/O mode. This
  avoids creating mappings for small files while still providing direct
  access to their bytes. The value can be specified in bytes or with a
  size suffix as above. The default is 64 KiB. A value of 0 disables eager
  reading. The maximum allowed value is 1 MiB.

- `open_mode=mmap`|`read`:
  Chooses between memory-mapped I/O (`mmap`) and using "standard" read
  calls (`pread`) to access file data. The default is `mmap`, which is
  generally more efficient. If you have trouble with e.g. unreliable
  hardware or unstable network filesystems, this can easily cause a
  process accessing a memory-mapped file to crash with a bus error
  (`SIGBUS`). In such cases, you can try switching to `read` mode, which
  should prevent such crashes and deliver proper I/O error messages that
  can be useful for finding the root cause of the problem.

### DWARFS\_LOG\_MEMORY\_USAGE

The `DWARFS_LOG_MEMORY_USAGE` environment variable can be set to a
file path to enable logging of memory usage statistics in TSV format.
It will log `total` (i.e. `anon` + `file`), `anon`, `file`, and
`allocated` memory usage in bytes over time. The `allocated` column
is only present if DwarFS was build against `jemalloc`. This currently
only works for `mkdwarfs`.

### SOURCE\_DATE\_EPOCH

The `SOURCE_DATE_EPOCH` environment variable is read by `mkdwarfs`
and affects timestamps during fresh file system creation.
See [mkdwarfs(1)](mkdwarfs.md) for details.

## AUTHOR

Written by Marcus Holland-Moritz.

## COPYRIGHT

Copyright (C) Marcus Holland-Moritz.

## SEE ALSO

[mkdwarfs(1)](mkdwarfs.md), [dwarfsextract(1)](dwarfsextract.md), [dwarfsck(1)](dwarfsck.md), [dwarfs(1)](dwarfs.md)

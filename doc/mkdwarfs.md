<!--
SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
SPDX-License-Identifier: MIT
-->

# mkdwarfs(1) -- create highly compressed read-only file systems

## SYNOPSIS

`mkdwarfs` `-i` *path* `-o` *file*\|`-` [*options*...]  
`mkdwarfs` `-o` *file*\|`-` [*options*...] [`--`] *source* [*source*...]  
`mkdwarfs` `--input-list=`*file*\|`-` `-o` *file*\|`-` [*options*...]  
`mkdwarfs` `-i` *file* `-o` *file*\|`-` `--recompress` [*options*...]

## DESCRIPTION

**mkdwarfs** allows you to create highly compressed, read-only file systems
in the DwarFS format. DwarFS is similar to file systems like SquashFS,
cramfs or CromFS, but it has some distinct features. For more detail,
see [dwarfs(1)](dwarfs.md).

In its simplest usage form, you can create a file system containing the
full contents of `/path/dir` with:

    mkdwarfs -i /path/dir -o image.dwarfs

You can also combine multiple sources:

    mkdwarfs -o image.dwarfs /foo/bar/ /var/tmp/ /opt/bla random.txt

A trailing slash adds a directory's contents to the image root. Without a
trailing slash, the directory itself is added. Files are added at the image
root. A trailing slash on a directory symlink follows its target. Sources
are processed in order. Collisions produce warnings. The first entry wins
and directories are merged recursively, keeping the first directory's
metadata. Specifying a single source with a trailing slash is equivalent to
using `--input`. See [root metadata defaults](#root-metadata-defaults) for
how multiple sources determine the root directory's attributes.

After that, you can mount it using [dwarfs(1)](dwarfs.md):

    dwarfs image.dwarfs /path/to/mountpoint

## OPTIONS

Input and output can be specified as follows:

- `-i`, `--input=`*path*|*file*:
  Path to the root directory containing the files from which you want to
  build a file system. If the `--recompress` option is given, this argument
  is the source filesystem.

- `--input-list=`*file*|`-`:
  Read a description of the logical contents of the target file system from a
  file or from stdin. The description can be in any of the formats accepted by
  `--input-list-format`. See [INPUT LIST FORMATS](#input-list-formats) for
  details. If you want files to be stored in the exact same order as read from
  this description, you must also pass `--order=none`. This option implicitly
  enables both `--with-devices` and `--with-specials`. Any relative physical
  paths in the description are resolved against the path given by `--input`,
  or the current directory if `--input` was omitted.

- `--input-list-format=`*plain*|*gen_init_cpio*|*jsonl*:
  Select how the `--input-list` should be interpreted. Defaults to `plain`.
  The `plain` format retains the legacy `--input-list` semantics.
  See [INPUT LIST FORMATS](#input-list-formats) for details.

- `-o`, `--output=`*file*|`-`:
  File name of the output filesystem or `-` to write the filesystem to stdout.

- `-f`, `--force`:
  Force the output file to be overwritten if it already exists.

Most other options are concerned with compression tuning:

- `-l`, `--compress-level=`*value*:
  Compression level to use for the filesystem. **If you are unsure, please
  stick to the default level of 7.** This is intended to provide some
  sensible defaults and will depend on which compression libraries were
  available at build time. **The default level has been chosen to provide
  you with the best possible compression while still keeping the file
  system very fast to access.** Levels 8 and 9 will switch to LZMA
  compression (when available), which will likely reduce the file system
  image size, but will make it about an order of magnitude slower to
  access, so reserve these levels for cases where you only need to access
  the data infrequently. This `-l` option is meant to be the "easy"
  interface to configure `mkdwarfs`, and it will actually pick defaults
  for seven distinct options: `--block-size-bits`, `--compression`,
  `--schema-compression`, `--metadata-compression`, `--window-size`,
  `--window-step` and `--order`. See the output of `mkdwarfs -H` for
  a table listing the exact defaults used for each compression level.

- `--categorize`[`=`*categorizer*[`,`...]]:
  Enable one or more categorizers in the given order.
  See [CATEGORIZERS](#categorizers) for more details.

- `-S`, `--block-size-bits=`*value*:
  The block size used for the compressed filesystem. The actual block size
  is two to the power of this value. Larger block sizes will offer better
  overall compression ratios, but will be slower and consume more memory
  when actually using the filesystem, as blocks will have to be fully or at
  least partially decompressed into memory. Values between 20 and 26, i.e.
  between 1MiB and 64MiB, usually work quite well. The block size also
  determines how much memory the segmenter and the compressors need while
  building the image. See
  [Segmenting and Compression Memory](#segmenting-and-compression-memory)
  for details.

- `-N`, `--num-workers=`*value*:
  Number of worker threads used for building the filesystem. This defaults
  to the number of processors available on your system. Use this option if
  you want to limit the resources used by `mkdwarfs` or to optimize build
  speed. This option only affects the compression phase directly, but
  it is also used as a default for both `--num-scanner-workers` and
  `--num-segmenter-workers`. During the compression phase, the worker
  threads are used to compress the individual filesystem blocks in the
  background. Ordering, segmenting and block building are single-threaded
  and run independently for each category.

- `--compress-niceness=`*value*:
  Set the niceness of compression worker threads. Defaults to 5. This
  ensures the ordering and segmenting threads are prioritised over compression
  as they provide the data to the compression workers. On Windows, the values
  are mapped as follows: 0 (zero) is mapped to "normal" priority, 1 to 5 are
  mapped to "below normal" priority, 6 to 10 are mapped to "lowest" priority
  and values greater than 10 are mapped to "background" priority.

- `--estimate-compression-memory`:
  This option will show an estimate of the per-thread memory requirements of
  the currently configured compressor, at the configured block size. It will
  immediately exit after printing the estimate. Combine it with the `-S` and
  `-C` options you intend to use. Since the estimate is *per worker thread*,
  the total has to be multiplied by `-N`. With a large block size and an
  aggressive algorithm, this can easily reach double-digit gigabytes per
  thread. See
  [Segmenting and Compression Memory](#segmenting-and-compression-memory)
  for details.

- `--num-walk-workers=`*value*:
  Number of worker threads used for walking the input file system. By default,
  `mkdwarfs` uses a single-threaded implementation that avoids synchronization
  overhead and keeps memory usage to a minimum. But this is not ideal for
  cases where the input file system is slow to access, e.g. for remote file
  systems, or, incidentally, mounted DwarFS images, where a file access can
  potentially require large blocks to be decompressed. In cases like this,
  it's worth enabling multiple walk workers; it can even be worth enabling
  more workers than the number of CPU cores, as the workers will mostly be
  idle waiting for I/O operations to complete. However, especially with
  rotating disks, the single-threaded implementation is usually faster than
  the multi-threaded one.

- `--num-scanner-workers=`*value*:
  Number of worker threads used for scanning files. Use this option if you
  want to limit the resources used by `mkdwarfs` or to optimize build speed.
  This option affects only the scanning phase. By default, the same value is
  used as for `--num-workers`.
  In the scanning phase, the worker threads are used to scan files in the
  background as they are discovered. File scanning includes checksumming
  for de-duplication as well as (optionally) checksumming for similarity
  computation, depending on the `--order` option. File discovery itself
  is single-threaded and runs independently from the scanning threads.

- `--num-segmenter-workers=`*value*:
  Number of worker threads used for segmenting the input data. By default,
  the same value is used as for `--num-workers`.
  Segmenting the input data is one of the most time consuming tasks when
  building a file system, and cannot easily be parallelized. However, when
  using the categorizer, a separate segmenter will be used for each category
  (and subcategory, if present). This option controls how many segmenters
  can run simultaneously. When `--compress-niceness` is set to the default,
  segmenter threads will always have a higher priority than compression
  threads, making sure that compression doesn't slow down segmentation.
  This option also controls the number of threads used for ordering the
  input to the segmenter.

- `--num-file-prep-workers=`*value*:
  Number of workers used to open, map and prefetch input files ahead of
  segmentation. Passing `0` prepares each file on demand with no prefetching.
  The default is `2`. In addition to opening and mapping files ahead of time,
  on systems that support it, preparation includes issuing `MADV_WILLNEED`
  for up to 64 MiB of the current category's fragments per file. This can
  improve cold-cache and remote file system performance significantly.

- `--file-prep-queue-size=`*value*:
  Maximum number of queued file preparations per category. The default is
  `64`. With `--num-file-prep-workers=0`, files are prepared synchronously
  and this option has no effect.

- `-B`, `--max-lookback-blocks=[*category*`::`]`*value*:
  Specify how many of the most recent blocks to scan for duplicate segments.
  By default, only the current block will be scanned (`-B 1`). The larger this
  number, the more duplicate segments will likely be found, which may further
  improve compression. Impact on compression speed should be minimal, but this
  could cause resulting filesystem to be less efficient to use, as single small
  files can now potentially span multiple filesystem blocks. Definitely avoid
  passing large values (i.e. larger than 10) here, especially in combination
  with large block sizes, unless you know *exactly* what you are doing. To give
  give you an idea, using `-S 26` (i.e. 64 MiB blocks) with `-B 32` means
  that in the worst case, to read a single file of less than 1 MiB in size,
  the file system may have to decompress 2 GiB of data. You have been warned.
  See [Virtual Block Size](#virtual-block-size) for more details. Passing
  `-B0` will completely disable duplicate segment search. This option also
  has a significant impact on memory usage while building the image. See
  [Segmenting and Compression Memory](#segmenting-and-compression-memory)
  for details.

- `-W`, `--window-size=[*category*`::`]`*value*:
  Window size of cyclic hash used for segmenting. This is an exponent
  to a base of two. Cyclic hashes are used by `mkdwarfs` for finding
  identical segments across multiple files. This is done on top of duplicate
  file detection. If a reasonable amount of duplicate segments is found,
  this means less blocks will be used in the filesystem and potentially
  less memory will be used when accessing the filesystem. It doesn't
  necessarily mean that the filesystem will be much smaller, as this removes
  redundancy that cannot be exploited by the block compression any longer.
  But it shouldn't make the resulting filesystem any bigger. This option
  is used along with `--window-step` to determine how extensive this
  segment search will be. The smaller the window sizes, the more segments
  will obviously be found. However, this also means files will become more
  fragmented and thus the filesystem can be slower to use and metadata
  size will grow. Passing `-W0` will completely disable duplicate segment
  search.

- `-w`, `--window-step=[*category*`::`]`*value*:
  This option specifies how often cyclic hash values are stored for lookup.
  It is specified relative to the window size, as a base-2 exponent that
  divides the window size. As a concrete example, if `--window-size=16`
  and `--window-step=1`, then a cyclic hash across 65536 bytes will be stored
  at every 32768 bytes of input data. If `--window-step=2`, then a hash value
  will be stored at every 16384 bytes. This means that not every possible
  65536-byte duplicate segment will be detected, but it is guaranteed that
  all duplicate segments of (`window_size` + `window_step`) bytes or more
  will be detected (unless they span across block boundaries, of course).
  If you use a larger value for this option, the increments become *smaller*,
  and `mkdwarfs` will be slightly slower and use more memory.

- `--bloom-filter-size`=[*category*`::`]*value*:
  The segmenting algorithm uses a bloom filter to determine quickly if there
  is *no* match at a given position. This will usually filter out more than
  97% of bad matches quickly with the default bloom filter size. The default
  of 4 is very close to the sweet spot for the default settings. Note that
  the actual bloom filter memory size is a function of the block size (`-S`),
  the window step size (`-w`), and the lookback size (`-B`). This option is
  merely another 2^n multiplier on top of that. With every increase of this
  option value by 1, the bloom filter memory size doubles, but the number of
  false positives is reduced by a factor of around 3.5. However, increasing the
  value also means the bloom filter is less likely to fit into the CPU cache.
  It's a trade-off and it's hardware-dependent. The impact of the bloom filter
  is more relevant as you increase the lookback size, as in addition to a
  "global" bloom filter, each lookback block has its own "local" bloom filter,
  so more filters need to be checked if a candidate isn't rejected by the
  global filter. This means that as you increase the lookback size, it may
  pay off to nudge this value up to 5 (if you have enough RAM to spare).
  It is usually not recommended to drop this below 4 unless you're under
  pressure to save memory, as it will noticeably hurt segmenter speed.

- `-L`, `--memory-limit=auto|`*value*:
  Approximately how much memory you want `mkdwarfs` to use during filesystem
  creation. What this actually limits depends on what `mkdwarfs` is doing.
  *When building a file system from input files*, it only affects the block
  manager component, i.e. the total size of filesystem blocks that have been
  produced by the segmenter but haven't been compressed and written to the
  output file yet. It does *not* cover the memory used by the compression
  algorithms, by the segmenter, or by the per-entry data structures. *When
  rewriting an existing image* (`--recompress`), it additionally takes the
  estimated memory usage of the compressor into account before a section is
  queued, so it is a much more meaningful limit in this case. This means
  that when building a new image, the memory used by `mkdwarfs` is very
  likely to be much larger than this limit. Also note that most memory is
  likely used by the compression algorithms, so if you're short on memory
  it can be worth tweaking the compression options. See
  `--estimate-compression-memory` and [MEMORY USAGE](#memory-usage) for
  details. The default `auto` mode will take into account the number of
  workers, the block size, and the amount of system memory to try to compute
  a reasonable limit.

- `-C`, `--compression=`[*category*`::`]*algorithm*[`:`*algopt*[`=`*value*][`:`...]]:
  The compression algorithm and configuration used for file system data.
  The value for this option is a colon-separated list. The first item is
  the compression algorithm, the remaining item are its options. Options
  can be either boolean or have a value. For details on which algorithms
  and options are available, see the output of `mkdwarfs --help`. `zstd`
  will give you the best compression while still keeping decompression
  *very* fast. `lzma` will compress even better, but decompression will
  be around ten times slower.

- `--schema-compression=`*algorithm*[`:`*algopt*[`=`*value*][`,`...]]:
  The compression algorithm and configuration used for the metadata schema.
  Takes the same arguments as `--compression` above. The schema is *very*
  small, in the hundreds of bytes, so this is only relevant for extremely
  small file systems. The default (`zstd`) has shown to provide considerably
  better results than any other algorithms.

- `--metadata-compression=`*algorithm*[`:`*algopt*[`=`*value*][`,`...]]:
  The compression algorithm and configuration used for the metadata.
  Takes the same arguments as `--compression` above. The metadata has been
  optimized for very little redundancy and leaving it uncompressed, the
  default for all levels below 7, has the benefit that it can be mapped
  to memory and used directly. This improves mount time for large file
  systems compared to e.g. an lzma compressed metadata block. If you don't
  care about mount time, you can safely choose `lzma` compression here, as
  the data will only have to be decompressed once when mounting the image.

- `--history-compression=`*algorithm*[`:`*algopt*[`=`*value*][`,`...]]:
  The compression algorithm and configuration used for the file system
  history. Takes the same arguments as `--compression` above. Like the
  schema, history blocks are typically very small, so the default is the
  same as for schema compression. This is irrelevant if `--no-history`
  is present.

- `--recompress`[`=all`|`=block`|`=metadata`|`=none`]:
  Take an existing DwarFS file system and recompress it using different
  compression algorithms. If no argument or `all` is given, all sections
  in the file system image will be recompressed. Note that *only* the
  compression algorithms, i.e. the `--compression`, `--schema-compression`
  and `--metadata-compression` options, have an impact on how the new file
  system is written. Other options, e.g. `--block-size-bits` or `--order`,
  have no impact. If `none` is given as an argument, none of the sections
  will be recompressed, but the file system is still rewritten in the
  latest file system format. This is an easy way of upgrading an old file
  system image to a new format. If `block` or `metadata` is given, only
  the block sections (i.e. the actual file data) or the metadata sections
  are recompressed. This can be useful if you want to switch from compressed
  metadata to uncompressed metadata without having to rebuild or recompress
  all the other data. See also `--rebuild-metadata` and `--change-block-size`,
  which go way beyond just recompressing existing blocks. Note that when
  recompressing blocks with metadata-dependent compression algorithms (e.g.
  FLAC), the category metadata must be present in the file system metadata.
  If the file system has been created with `--no-category-metadata`, this
  is no longer possible. Also note that even *if* category metadata is present,
  recompressing blocks with a metadata-dependent compression algorithm may
  require the use of `--change-block-size`, as the compression algorithm may
  have specific granularity requirements, which the blocks as previously stored
  may not satisfy.

- `--rebuild-metadata`:
  Completely rebuild the metadata block. This will upgrade the internal format
  of the metadata to the latest version instead of just recompressing the
  metadata block. Implies `--recompress=metadata`. This will take into account
  the following options: `--set-owner`, `--set-group`, `--set-time`,
  `--keep-all-times`, `--time-resolution`, `--chmod`, `--pack-metadata`,
  `--no-metadata-version-history`, `--no-category-names`, `--no-category-metadata`,
  and `--no-create-timestamp`. Note that most of these operations are not
  reversible, e.g. if you set a global owner or group, you cannot get back
  the original owners and groups.

- `--rebuild-metadata-source-os-hint=`*osname*:
  With `--rebuild-metadata`, provide a hint about the source operating system
  that was used to create the original file system. This will only be used if
  the operating system cannot be determined from the original file system.

- `--change-block-size`:
  Change the block size while recompressing. This will change the block size
  according to the size given in `--block-size-bits`. Even if the block size
  is unchanged, this will still re-order and re-compress *all* blocks. Implies
  `--recompress=all` and `--rebuild-metadata`. Note that changing the block
  size to a different value and then back to the original value is not guaranteed
  to produce a bit-identical file system image. Also note that this will not
  affect the [Virtual Block Size](#virtual-block-size) of the file system.

- `--no-metadata-version-history`:
  By default, when rebuilding the metadata block, a small history entry will
  be added to the metadata block to keep track of versions and options across
  metadata rebuilds. It is recommended to keep this history, as it allows for
  better understanding of how the metadata block has changed over time and
  why it may be lacking certain features. If you know what you're doing, you
  can use this option to disable this history completely.

- `--recompress-categories=`[`!`]*category*[`,`...]:
  When `--recompress` is set to `all` or `block`, this option controls
  which categories of blocks will be recompressed. Adding a `!` in front
  of the list allows you to specify which categories will *not* be
  recompressed. Cannot be used with `--change-block-size`.

- `-P`, `--pack-metadata=auto`|`none`|[`all`|`chunk_table`|`directories`|`shared_files`|`names`|`names_index`|`symlinks`|`symlinks_index`|`force`|`plain`[`,`...]]:
  Which metadata information to store in packed format. This is primarily
  useful when storing metadata uncompressed, as it allows for smaller
  metadata block size without having to turn on compression. Keep in mind,
  though, that *most* of the packed data must be unpacked into memory when
  reading the file system. If you want a purely memory-mappable metadata
  block, leave this at the default (`auto`), which will turn on `names` and
  `symlinks` packing if these actually help save data.
  Tweaking these options is mostly interesting when dealing with file
  systems that contain hundreds of thousands of files.
  See [Metadata Packing](#metadata-packing) for more details.

- `--set-owner=`*uid*:
  Set the owner for all entities in the file system. This can reduce the
  size of the file system. If the input only has a single owner already,
  setting this won't make any difference.

- `--set-group=`*gid*:
  Set the group for all entities in the file system. This can reduce the
  size of the file system. If the input only has a single group already,
  setting this won't make any difference.

- `--set-time=now`|*iso-8601-string*|*unix-timestamp*:
  Set the time stamps for all entities to this value. This can significantly
  reduce the size of the file system. You can pass the string `now` for the
  current time, an ISO 8601 string (UTC), or a Unix timestamp (seconds since
  the epoch). Both the ISO 8601 seconds field and the Unix timestamp may have
  a fractional part of up to nine digits, e.g. `2020-01-01T01:02:03.123456789`
  or `1577840523.1234`. Use `--time-resolution` if you need to preserve those
  sub-second digits. Older DwarFS versions (before v0.16.0) will ignore the
  sub-second part of the timestamp specified with `--set-time`. Timestamps
  before the Unix epoch are not supported.
  The ISO 8601 string supports a space character instead of the `T` between
  date and time and supports dashes as separators. Seconds or the full time
  part may be omitted as long as this doesn't turn the whole string into a
  single number (i.e. `2008-03-17` is a date, but `20080317` is interpreted as
  Unix seconds).

- `--keep-all-times`:
  As of release 0.3.0, by default, `mkdwarfs` will only save the contents of
  the `mtime` field in order to save metadata space. If you want to save
  `atime` and `ctime` as well, use this option.

- `--time-resolution=`*value*[*unit*]|*unit*:
  Specify the resolution with which time stamps are stored. By default,
  time stamps are stored with second resolution. You can specify "odd"
  resolutions as well, e.g. something like 15 second resolution is
  entirely possible. Moving from second to minute resolution, for example,
  will save roughly 6 bits per file system entry in the metadata block.
  The value must always be integral. Various units are supported, e.g.
  `ns`, `us`, `ms`, `s`, `m`, `h`, `d`, or their longer equivalents `nsec`,
  `usec`, `msec`, `sec`, `min`, `hour`, and `day`. If no unit is given,
  the value is assumed to be in seconds. Units can also be given without
  a value, in which case a value of 1 is assumed. When rebuilding the
  metadata, the resolution can be changed, but it cannot be increased,
  e.g. you cannot go from minute to second resolution. Also, changing
  the resolution requires that the new resolution is an integer multiple
  of the old resolution, e.g. you can go from 15 second to 30 second
  resolution, but not from 15 second to 20 second resolution. The only
  exception is that when `--set-time` replaces all inode timestamps, any
  supported resolution can then be specified, including a finer resolution.
  Without an explicit `--time-resolution`, rebuilding preserves the existing
  resolution.

- `--chmod=`*mode*[`,`*mode*]...|`norm`:
  Recursively changes the mode bits of all entries in the generated file system.
  Accepts the same mode specifications as the `chmod` utility and additionally
  supports the `D` and `F` modifiers to limit a specification to directories
  or non-directories. As a special case, you can pass `--chmod=norm` to
  "normalize" the permissions across the file system; this is equivalent to
  using `--chmod=ug-st,=Xr`.

- `--synthetic-time=now`|*iso-8601-string*|*unix-timestamp*:
  When using `--input-list`, this can be used to set the default timestamps
  for entries without a physical source. Without this option, the default is
  taken from `SOURCE_DATE_EPOCH` if set, otherwise the input-list file's
  modification time when reading from a file, the current time when reading
  from stdin, or zero for when reading from stdin and `--reproducible` is
  given on the command line as well. A synthetic root also uses this value
  unless overridden by `--root-like` or `--root-time`. See `--set-time` for
  supported formats. Fractional timestamps, including the input-list file's
  modification time and `now`, are preserved according to `--time-resolution`.

- `--root-mode=`*mode*:
  Set the synthetic root directory permissions when using *sources* (octal).
  Defaults to inherited metadata, or `0755` with synthetic attributes.

- `--root-owner=`*uid*:
  Set the synthetic root directory owner when using *sources*. Defaults to
  an inherited owner, or the effective user ID with synthetic attributes.

- `--root-group=`*gid*:
  Set the synthetic root directory group when using *sources*. Defaults to
  an inherited group, or the effective group ID with synthetic attributes.

- `--root-time=now`|*iso-8601-string*|*unix-timestamp*:
  Set the synthetic root directory timestamps explicitly. Without this option,
  timestamps follow the [root metadata defaults](#root-metadata-defaults).
  See `--set-time` for details on the supported formats. Fractional timestamps
  are preserved according to `--time-resolution`.

- `--root-like=`*directory*:
  Take the root directory metadata (permissions, owner, group, and timestamps)
  from an existing directory instead of using inferred or synthetic defaults.
  Explicit `--root-mode`, `--root-owner`, `--root-group`, and `--root-time`
  options override the corresponding default or inherited attributes.

- `--order=`[*category*`::`]`none`|`path`|`revpath`|`similarity`|`nilsimsa`[`:`*opt*[`=`*value*][`:`...]]|`explicit:file=`*file*:
  The order in which inodes will be written to the file system. Choosing `none`,
  the inodes will be stored in the order in which they are discovered. When
  using `--input-list`, this will preserve the order of the input list. With
  `path`, they will be sorted asciibetically by path name of the first file
  representing this inode. With `revpath`, they will also be ordered by path
  name, but the path is being traversed from the leaf to the root, i.e. files
  with the same name will be sorted next to each other. With `similarity`, they
  will be ordered using a simple, yet fast and efficient, similarity hash
  function.
  `nilsimsa` ordering uses a more sophisticated similarity function that is
  typically better than `similarity`, but can be significantly slower to
  determine a good ordering. Ordering uses a deterministic locality-sensitive
  algorithm with bounded candidate searches, which also scales to large numbers
  of unique files. The `level` option selects how much time and memory to
  trade for compression quality, the `passes` and `window` options allow for
  more fine-grained control. See [Nilsimsa Ordering](#nilsimsa-ordering)
  for details. The legacy `max-children` and `max-cluster-size` options are
  deprecated and will be ignored with a warning. They will be removed in a
  future release.
  `explicit` ordering allows you to specify a file that contains the paths
  in the desired order. Paths are *logical*, i.e. they refer to files in the
  resulting image, relative to its root. They may start with a leading `/`.
  The choice of ordering algorithm has significant impact on memory usage, see
  [De-duplication and Ordering](#de-duplication-and-ordering) for details.

- `--max-similarity-size=`*value*:
  Don't perform similarity ordering for fragments (or files if they are not split
  into fragments by a categorizer) larger than this size. This helps speed up
  scanning, especially on slow file systems. For large fragments, the gains from
  similarity ordering are relatively small. When this option is set to a non-zero
  value, fragments larger than the limit will be stored first, ordered by size in
  descending order.

- `-F`, `--filter=`*rule*:
  Add a filter rule. This option can be specified multiple times.
  Rules match paths within the generated file system.
  See [FILTER RULES](#filter-rules) for more details.

- `--debug-filter`[`=all`|`=excluded`|`=excluded-files`|`=files`|`=included`|`=included-files`]:
  Show the effect of the filter rules without creating a file system.
  If no argument is passed to the option, all included/excluded files and
  directories are shown (same as with `all`). `files` will omit all
  directories. `included` and `excluded` will only show the corresponding
  set of files/directories. `included-files` and `excluded-files` work
  as before, but again omit all directories.

- `--dereference`[`=symlinks`|`=external-symlinks`]:
  Follow symbolic links when scanning input. With the bare option (equivalent
  to `--dereference=symlinks`), all symbolic links are followed and stored as
  their referents, including directory symlinks. `external-symlinks` only
  follows links that are considered "unsafe", similar to `rsync`'s
  `--copy-unsafe-links` option. All other ("internal") links are stored as
  symlinks. Each dereferenced directory establishes a new safety boundary for
  its descendants. Broken links and directory cycles are reported and skipped.
  Without this option, all symbolic links are preserved.

- `--remove-empty-dirs`:
  Removes all empty directories from the output file system, recursively.
  This is particularly useful when using scripts that filter out a lot of
  file system entries.

- `--hollow`:
  Instead of actual file data, store each file as an empty sparse file with
  the same size as the original file. When accessing such a hollow file
  system, it will behave just as if all files were actually present, but
  the data will be read as zeros. This can be useful if you want a somewhat
  realistic representation of a file system, but you don't actually care
  about the file contents. This does not work with `--no-sparse-files` or
  when rewriting an existing image. You may want to set `--no-dedupe` and
  `--order=none` when using this option to speed up the build process.

- `--reproducible`:
  Enable the settings for producing bit-identical filesystem images. This
  is equivalent to `--no-create-timestamp` and `--no-history-timestamps`,
  and also implies `--uuid=nil` when writing a superblock. See also
  [Producing bit-identical images](#producing-bit-identical-images) for
  other reproducibility requirements. With multiple sources as input, the
  root directory uses [deterministic metadata defaults](#root-metadata-defaults)
  when no root metadata or time are specified. The command line is still
  recorded in the image history by default, so changes to arguments will affect
  the output. Use `--no-history-command-line` or `--no-history` as appropriate.

- `--no-backwards-compat`:
  Don't attempt to write a backwards-compatible file system. This will write
  the latest version of the file system format, which *can* make the output
  unreadable by older versions of the DwarFS tools. Usually, the output of
  `mkdwarfs` is backwards-compatible for at least two minor versions, e.g.
  an image produced by v0.16 can still be read by v0.14, unless it uses any
  new features that are not supported by the older version. This will be
  enabled automatically when re-writing an existing file system image that
  already uses a newer supported version of the file system format.

- `--with-devices`:
  Include character and block devices in the output file system. These are
  not included by default, and due to security measures in FUSE, they will
  never work in the mounted file system. However, they can still be copied
  out of the mounted file system, for example using `rsync`.

- `--with-specials`:
  Include named fifos and sockets in the output file system. These are not
  included by default.

- `--no-sparse-files`:
  By default, sparse files are detected and stored in a space-efficient
  manner. However, file system images with sparse files cannot be read
  by older versions of the DwarFS tools. If you need to maintain backward
  compatibility, you can use this option to disable sparse file support.
  Sparse files will then be processed and stored like regular files.

- `--header=`*file*:
  Read header from file and place it before the output filesystem image.
  Can be used with `--recompress` to add or replace a header.

- `--remove-header`:
  Remove header from a filesystem image. Only useful with `--recompress`.

- `--no-superblock`:
  Don't add a superblock to the file system. The superblock stores information
  such as the file system size, UUID, and file system label. If you don't need
  these features, you can disable the superblock.

- `--no-superblock-init`:
  Don't initialize superblock fields after writing a file system image. This
  only affects fields that are unknown at the time of writing the superblock,
  for example the file system size and the file system digests. This option
  is enabled automatically when the image is written to standard output. In
  this case, the superblock can be initialized later using `dwarfsck`.
  Known fields such as the UUID and label are unaffected; in particular,
  `--no-superblock-init` does not imply `--uuid=nil`.

- `--superblock-digests=auto`|`none`|`attr`|`tree`|`both`:
  Choose which filesystem digests to store in the output superblock. This
  selection specifies the *result*, including when rewriting an existing
  image: `none` stores neither digest, `attr` only the attribute digest,
  `tree` only the tree digest, and `both` stores both. By default, `auto`,
  will store both digests in regular file output, except for hollow file
  system images, for which it will only store the attribute digest. This
  also applies when rewriting an image. Any existing tree digest is discarded
  in `auto` mode if the image is known to be hollow. If hollow-ness is unknown,
  both digests are selected. Applicable digests are reused from the input
  image when possible. The attribute digest is invalidated when rebuilding
  metadata and is then recomputed. The tree digest can usually be preserved.
  Computing the tree digest requires reading every file's data and can be
  expensive, particularly for large sparse files. Digests can also be
  initialized later using `dwarfsck`.

  When writing images to standard output, or with `--no-superblock-init`, newly
  computed digests cannot be written back into the superblock. In these cases
  `auto` stores only digests already available from an input image. An explicit
  `attr`, `tree`, or `both` request fails if the required digests are
  unavailable.

  See [dwarfs-format(5)](dwarfs-format.md) for details on the digests.

- `--label=`*label*:
  Set the file system label. This can be used during initial file system
  creation, when recompressing an existing file system, or whenever a file
  system was created with a superblock. Unlike other superblock fields, the
  label can be changed at any time. Labels must be valid UTF-8 strings of at
  most 63 bytes. Labels that are invalid or too long will be rejected with
  an error. Use `--label=` to clear an inherited filesystem label.

- `--uuid=random`|`nil`|`keep`|*UUID*:
  Set the file system UUID to a random RFC 9562 v4 UUID (default for newly
  created file systems with a superblock), leave it empty (e.g. for
  bit-identical file system images), keep it (default when re-writing an
  image) or explicitly set an RFC 9562 UUID. `keep` preserves an existing
  nil UUID as well as an existing non-nil UUID; explicitly requesting `keep`
  when the source image has no superblock is an error. Rewriting an old image
  without a superblock generates a new UUID by default. The UUID can be
  initialized later using `dwarfsck`.

- `--image-size-alignment=`*value*:
  Align the file system image size to a multiple of this value. This can be
  useful e.g. when the file system image is going to be attached to a loop
  device which has a sector size requirement. This is 1 by default, meaning
  no extra padding is added. When rewriting an existing file system image,
  and if its alignment is known from the superblock, the alignment of the
  existing image is preserved unless this option is specified. Setting this
  to a value larger than 1 will insert a padding section if necessary.
  Alignment measures the filesystem image size *excluding* any prepended
  header. Padding is written before the section index, which remains the last
  section.

- `--no-section-index`:
  Don't add section index to file system. The section index is usually tiny
  and is used to speed up mount times for large file systems, as it avoids
  a full scan through the file system blocks to figure out their location.

- `--no-history`:
  Don't add any history information to a file system.

- `--no-history-timestamps`:
  Don't add timestamps to history entries. This is necessary, along with
  `--no-create-timestamp`, when trying to produce bit-identical file system
  images.

- `--no-history-command-line`:
  Don't record command line arguments in history entries.

- `--no-create-timestamp`:
  Don't add a creation timestamp. This is useful when bit-identical file
  system images are required to be produced from the same input. When
  rewriting an existing file system image, the creation timestamp is
  preserved. When rebuilding metadata during a rewrite, this option will
  actually remove any present creation timestamp.

- `--no-category-names`:
  Don't add category names to the file system. This is only relevant if
  the file system uses categories at all. Adding category names allows
  for setting per-category options when rewriting a file system, to get
  per-category info with `dwarfsck`, or to see the categories that have
  been identified in a file. This implicitly adds `--no-category-metadata`.

- `--no-category-metadata`:
  Don't add category metadata to the file system. This goes beyond just
  the category names and additionally stores the metadata identified
  during categorization. This metadata is needed for metadata-dependent
  compression algorithms (e.g. FLAC). So if you're planning to recompress
  categorized blocks from a metadata-independent to a metadata-dependent
  compression algorithm, this is going to be impossible if the metadata
  information is not available.

- `--no-hardlink-table`:
  Don't store hardlink counts in the inode table. If your input does not
  contain any hardlinks, there is no need to disable hardlink counts as
  counts of one won't consume any space in the metadata. Really the only
  reason why you might want to disable this is when you have lots of files,
  only a small number of them have hardlinks, and you want to save metadata
  space by all means. If you disable hardlink counts, the information will
  be reconstructed when the file system image is mounted, which consumes
  both time and memory, although this will usually only be noticeable for
  file system images with millions of files.

- `--no-dedupe`:
  Turn off file-level de-duplication. By default, a BLAKE3/256 hash will be
  computed for each de-duplication candidate file, and files with the same
  hash will be deduplicated without further checks (i.e. the file contents
  will *not* be compared). Note that turning off de-duplication is unlikely
  to save memory, and can easily *increase* memory usage. See
  [De-duplication and Ordering](#de-duplication-and-ordering).

- `--file-hash=none`:
  This option is deprecated and will be removed in a future release. For
  compatibility, `--file-hash=none` is equivalent to `--no-dedupe`. Any
  other value passed to this option will be ignored.

- `--log-level=`*name*:
  Specify a logging level.

- `--log-with-context`:
  Enable logging context regardless of level. By default, context is enabled
  if the level is `verbose`, `debug` or `trace`.

- `--no-check`:
  Skip the upfront integrity / checksum scan of the input filesystem before
  starting recompression. For large, potentially remote filesystems, this can
  save a significant amount of time because that initial validation pass is
  avoided. Errors will still be encountered if the input filesystem is not
  valid, but potentially only after a significant amount of time has been
  spent on recompression.

- `--no-progress`:
  Don't show progress output while building filesystem.

- `--progress=none`|`simple`|`ascii`|`unicode`:
  Choosing `none` is equivalent to specifying `--no-progress`. `simple`
  will print a single line of progress information whenever the progress
  has significantly changed, but at most once every 2 seconds. This is
  also the default when the output is not a tty. `unicode` is the default
  behaviour, which shows a nice progress bar and lots of additional
  information. If your terminal cannot deal with unicode characters,
  you can switch to `ascii`, which is like `unicode`, but looks less
  fancy.

- `--hotness-list=`*file*:
  A file containing the paths of all "hot" files for the "hotness"
  categorizer. Paths are *logical*, i.e. they refer to files in the
  resulting image, relative to its root. They may start with a leading `/`.

- `--incompressible-min-input-size=`*value*:
  The minimum size of a file to be checked for incompressibility when
  the `incompressible` categorizer is active.

- `--incompressible-block-size=`*value*:
  The block size used to test data for compressibility. This will also
  be the size of the fragments when `--incompressible-fragments` is used.

- `--incompressible-fragments`:
  Categorize individual fragments of a file as incompressible instead of
  only the file as a whole.

- `--incompressible-ratio=`*value*:
  The ratio above which a file or fragment is categorized as `incompressible`.

- `--incompressible-zstd-level=`*value*:
  The ZSTD compression level used for incompressible categorization.

- `--libmagic-category=`*category*`=`*glob*[`:`*glob*...]:
  Create a new category that selects whole files based on their MIME type as
  determined by libmagic. Types can be specified as globs, e.g. `image/*` or
  `text/*`. Multiple globs can be specified, separated by colons. Multiple
  `--libmagic-category` options can be specified to define more than one
  category. The newly defined categories can be used just like any other
  category with any option that accepts a category name.

- `--libmagic-max-bytes=`*value*:
  The maximum number of bytes read from a file to determine its libmagic type.
  The default is 64 KiB. The value can be specified with a size suffix.

- `--libmagic-database=`*file*:
  Use a custom libmagic database file (`magic.mgc`) instead of the default or
  built-in database. Static release builds contain a built-in, compressed
  database matching the libmagic version used to build the binary. All other
  builds will use the system database file by default.

- `-h`, `--help`:
  Show usage and the most common basic options.

- `-H`, `--long-help`:
  Show full usage with all options, including defaults, compression level
  detail and supported compression algorithms.

- `--man`:
  If the project was built with support for built-in manual pages, this
  option will show the manual page. If supported by the terminal and a
  suitable pager (e.g. `less`) is found, the manual page is displayed
  in the pager.

## ENVIRONMENT VARIABLES

See [dwarfs-env(7)](dwarfs-env.md) for environment variables that
influence the behavior of `mkdwarfs`.

## EXIT CODES

Upon successful completion, `mkdwarfs` will exit with exit code 0. If an
unrecoverable error occurs (i.e. no valid file system image has been produced),
it will exit with exit code 1. If any errors have occurred (e.g. not all input
files could be read), the exit code will be 2.

## CATEGORIZERS

Categorizers will inspect the input files in the scanning phase and try to
assign them a category. Each categorizer can define a set of categories,
and each of these categories can optionally support subcategories.

Running `mkdwarfs` with the `-H` or `--long-help` option will display the
list of available categorizers and the categories they emit. Categorizers
may come with their own set of options if they allow for configuration.

Some categorizers are only useful if at least some of the configuration for
`mkdwarfs` is category-dependent. The options that can be configured per
category are `--compression`, `--order`, `--max-lookback-blocks`,
`--window-size`, `--window-step`, and `--bloom-filter-size`. For example,
the `incompressible` categorizer is really only useful if set the compression
to `null` for this category.

The resulting configuration matrix can be quite overwhelming, which is why
`mkdwarfs` will run with a reasonable set of defaults if you specify the
`--categorize` option with no arguments. These defaults are also dependent
on the chosen compression level.

In case of categorizers with multiple categories, you can override each
option per category (e.g. `pcmaudio/waveform` and `pcmaudio/metadata` for
the `pcmaudio` categorizer).

It's also worth noting that the order in which the categorizers are given
is important. The first categorizer that will successfully categorize a
file wins and, if possible, no other categorizers will run on the same
file.

### "libmagic" Categorizer

The `libmagic` categorizer uses the libmagic library that is part of the
`file` utility to determine the MIME type of each input file. Using the
`--libmagic-category` option, you can define categories of files based on
their MIME type. For example, if you wanted to group already compressed
image files into an `images` category, you could use something like:

```
--libmagic-category=image=image/png:image/jpeg:image/gif
```

The `--libmagic-category` option accepts wildcards, so you could also use
`text=text/*` to group all text files into a `text` category.

### "incompressible" Categorizer

The `incompressible` categorizer will try to compress each input with a
very fast compression algorithm (`zstd` using a negative compression level
by default). If it turns out that this doesn't reduce the size of the input
significantly, the input will be categorized as `incompressible`.

You can use the `incompressible` categorizer in two modes: whole-file or
fragmented categorization. In the former, the whole input file will be
categorized, whereas in the latter, each file can be further broken down
into compressible and incompressible fragments. The size of these fragments
will be equal to the block size used for categorization.

It makes sense to use this categorizer as the last in a list of multiple
categorizers. Not only because it'll likely have the biggest overhead, but
also because it can wrongly classify data as incompressible that can be
compressed properly with a specialized algorithm (e.g. audio data).

### "pcmaudio" Categorizer

The `pcmaudio` categorizer can identify and categorize a wide range of
uncompressed audio data such as `.wav`, `.aiff` and more obscure formats.

It produces two different categories: `pcmaudio/waveform` for the actual
waveform data, and `pcmaudio/metadata` for all other data in the file such
as the file header. The `pcmaudio/waveform` category is again divided into
many subcategories depending on the type of waveform data (e.g. number of
channels, bit depth, byte order, etc.).

In order to efficiently compress `pcmaudio/waveform` data, a suitable
compression algorithm must be selected for this category. `mkdwarfs`
currently supports `flac` compression, which offers the best ratio of
compression speed and achievable compression ratio.

It is worth noting that options such as `--window-size` will operate on
*sample* granularity instead of *byte* granularity when processing
`pcmaudio/waveform` data, where *sample* granularity means one sample
for each channel. For example, a 16-bit stereo file would have a
granularity of 4 bytes and thus `--window-size=10` would refer to a
4 KiB window instead of a 1 KiB windows.

### "fits" Categorizer

The `fits` categorizer identifies [FITS](https://fits.gsfc.nasa.gov/) files
used primarily in astrophotography.

Like the `pcmaudio` categorizer, it produces two categories: `fits/image`
for the actual image data, and `fits/metadata` for all other data in the
file such as the file header. Also like the `pcmaudio/waveform` category,
the `fits/image` category is further divided into subcategories depending
on the type of image data (e.g. bits per pixel, number of components).

In order to efficiently compress `fits/image` data, `mkdwarfs` offers the
`ricepp` compression algorithm, which is a C++ implementation of the
[Rice compression algorithm](https://arc.aiaa.org/doi/10.2514/6.1993-4541).

Just like for `pcmaudio`, options such as `--window-size` will operate on
*pixel* granularity instead of *byte* granularity when processing `fits/image`
data, where *pixel* granularity means *all* components of a pixel (e.g. a
16-bit RGB image would have a granularity of 6 bytes).

### "binary" Categorizer

The `binary` categorizer identifies executable files and shared libraries
in ELF, PE, and Mach-O formats. More formats may be added in the future.
Subcategories will be created based on attributes such as architecture or
endianness. For ELF, PE, and thin Mach-O, the whole file will be categorized
as a single fragment. For fat Mach-O files, each architecture slice will be
treated as a separate fragment and any data/padding before, between, or after
slices will be categorized separately. Fat Mach-O slices and thin Mach-O files
share the same subcategories.

### "hotness" Categorizer

The `hotness` categorizer will simply categorize files given in a hotness
list as `hot`. Matching uses *logical* paths in the image, not physical
source paths. All other files will be passed to categorizers further down
the chain. This is intended to be used along with the `analysis_file` and
`preload_category` options of the `dwarfs` FUSE driver to keep "hot" files
clustered and potentially pre-cache them when mounting the file system.

It is quite possible that this categorizer will be replaced by a more
general mechanism to specify per-file categories in the future.

## TIPS & TRICKS

### Compression Ratio vs Decompression Speed

If high compression ratio is your primary goal, definitely go for lzma
compression. However, I've found that it's only about 10% better than
zstd at the highest level. The big advantage of zstd over lzma is that
its decompression speed is about an order of magnitude faster. So if
you're extensively using the compressed file system, you'll probably
find that it's much faster with zstd.

### Block, Schema and Metadata Compression

DwarFS filesystems consist of three distinct parts of data: A potentially
large number of blocks, which store actual file data and are decompressed
on demand, as well as one schema and one metadata section. The schema is
tiny, typically less than 1000 bytes, and holds the details for how to
interpret the metadata. The schema needs to be read into memory once and
is subsequently never accessed again. The metadata itself is compressed
by default, but it doesn't have to be. Actually, if you drop the compression
level from 7 (the default) to 6, the only difference is that the metadata
is left uncompressed. This can be useful if mounting speed of the file
system is important, as the uncompressed metadata part of the file can
then simply be mapped into memory.

### Metadata Packing

The filesystem metadata is stored in Frozen, a library that provides
serialization of data structures defined in
[Thrift IDL](https://github.com/facebook/fbthrift/) into an extremely
compact representation that can be used in-place without the need for
deserialization. It is very well suited for persistent, memory-mappable
data. With Frozen, you essentially only "pay for what you use": if fields
are defined in the IDL, but they always hold the same value (or are not
used at all), not a single bit will be allocated for this field even if
you have a list of millions of items.

Frozen metadata has relatively low redundancy and doesn't compress well,
but you can still save around 30-50% by enabling compression. However,
this means that upon reading the filesystem, you will first have to
fully decompress the metadata block and keep it in memory. An uncompressed
block could simply be mapped into memory and would be instantly usable.
So, if e.g. mounting speed is a concern, it would make sense to disable
metadata compression, in particular for large filesystems.

However, there are several options to choose from that allow you to
further reduce metadata size without having to compress the metadata.
These options are controlled by the `--pack-metadata` option.

- `auto`:
  This is the default. It will enable both `names` and `symlinks`.

- `none`:
  Don't enable any packing. However, string tables (i.e. names and
  symlinks) will still be stored in "compact" rather than "plain"
  format. In order to force storage in plain format, use `plain`.

- `all`:
  Enable all packing options. This does *not* force packing of
  string tables (i.e. names and symlinks) if the packing would
  actually increase the size, which can happen if the string tables
  are actually small. In order to force string table packing, use
  `all,force`.

- `chunk_table`:
  Delta-compress chunk tables. This can reduce the size of the
  chunk tables for large file systems and help compression, however,
  it will likely require a lot of memory when unpacking the tables
  again. Only use this if you know what you're doing.

- `directories`:
  Pack directories table by storing first entry pointers delta-
  compressed and completely removing parent directory pointers.
  The parent directory pointers can be rebuilt by tree traversal
  when the filesystem is loaded. If you have a large number of
  directories, this can reduce the metadata size, however, it
  will likely require a lot of memory when unpacking the tables
  again. Only use this if you know what you're doing.

- `shared_files`:
  Pack shared files table. This is only useful if the filesystem
  contains lots of non-hardlinked duplicates. It gets more efficient
  the more copies of a file are in the filesystem.

- `names`,`symlinks`:
  Compress the names and symlink targets using the
  [fsst](https://github.com/cwida/fsst) compression scheme. This
  compresses each individual entry separately using a small,
  custom symbol table, and it's surprisingly efficient. It is
  not uncommon for names to make up for 50-70% of the metadata,
  and fsst compression typically reduces the size by a factor
  of two. The entries can be decompressed individually, so no
  extra memory is used when accessing the filesystem (except for
  the symbol table, which is only a few hundred bytes). This is
  enabled by default. For small filesystems, it's possible that
  the compressed strings plus symbol table are actually larger
  than the uncompressed strings. If this is the case, the strings
  will be stored uncompressed, unless `force` is also specified.

- `names_index`,`symlinks_index`:
  Delta-compress the names and symlink targets indices. The same
  caveats apply as for `chunk_table`.

- `force`:
  Forces the compression of the `names` and `symlinks` tables,
  even if that would make them use more memory than the
  uncompressed tables. This is really only useful for testing
  and development.

- `plain`:
  Store string tables in "plain" format. The plain format uses
  Frozen thrift arrays and was used in earlier metadata versions.
  It is useful for debugging, but wastes up to one byte per string.

To give you an idea of the metadata size using different packing options,
here's the size of the metadata block for the Ubuntu 20.04.2.0 Desktop
ISO image. There are just over 200,000 files in this image. The ZSTD
and LZMA columns show to what fraction it is possible to reduce the
metadata size by additional compression. That fraction is relative to
the corresponding packing option.

    ---------|---------------|-----------|---------|---------
     Packing | Metadata Size | Relative  | ZSTD    | LZMA
    ---------|---------------|-----------|---------|---------
     auto    |     5,301,177 |   100.00% |  57.33% |  49.29%
     all     |     4,952,859 |    93.43% |  50.46% |  46.45%
     none    |     6,337,294 |   119.55% |  47.70% |  41.37%
     plain   |     6,430,275 |   121.30% |  48.36% |  41.37%
    ---------|---------------|-----------|---------|---------

So, the default (`auto`) is roughly 20% smaller than not using any
packing (`none` or `plain`). Enabling `all` packing options doesn't
reduce the size much more. However, it *does* help if you want to
further compress the block. So, if you're really desperately trying
to reduce the image size, enabling `all` packing would be an option
at the cost of using a lot more memory when using the filesystem.

### Producing bit-identical images

By default, images produced by `mkdwarfs` will not be identical
over multiple runs. This is due to time stamps that are being added
to the file system image.

Use `--reproducible` to omit the creation and history timestamps and
write a nil UUID if the image contains a superblock. Equivalently, you
can pass `--no-create-timestamp` and either `--no-history-timestamps`
or `--no-history`, plus `--uuid=nil` when writing a superblock. With
multiple *sources*, the synthetic root's timestamps will be set according
to [root metadata defaults](#root-metadata-defaults). This avoids having
to specify `--root-time` or `--root-like` only to make the synthetic root
reproducible. Note, however, that `--keep-all-times` can store access
times that change when files are read, so it can prevent builds from being
reproducible.

Another more subtle requirement for bit-identical images is that if
you're using `--categorize`, the `--num-segmenter-workers` is kept
constant. Since the default number of workers depends on the physical
processor count, if you want images produced on different systems with
different processor count to be bit-identical, you should explicitly
set the number of segmenter workers.

For fresh filesystem builds, the `SOURCE_DATE_EPOCH` environment variable
can specify a non-negative integer Unix timestamp (in seconds) to be used
instead of the current system time for the filesystem creation timestamp and new
history entries. It also clamps timestamps (mtime, atime, ctime) in the
input to this epoch if they refer to a later time. Older timestamps are
preserved. An explicit `--set-time` overrides this clamping. The behaviour
enabled by `SOURCE_DATE_EPOCH` is completely independent of `--reproducible`.
Options to omit timestamps from the output image still take precedence.
An invalid value is an error for fresh builds. When rewriting an existing
filesystem, `SOURCE_DATE_EPOCH` is ignored with a warning.

### Root Metadata Defaults

Unless `--root-like` is specified, the synthetic root's metadata defaults
are selected in the following order:

1. If all sources are named entries (without trailing slashes) with the
   same parent directory, inherit that parent's metadata.

2. Otherwise, if the first source contributes the contents of a directory
   (with a trailing slash), inherit that directory's metadata.

3. Otherwise, use synthetic permissions (`0755`), owner and group (the
   effective user and group IDs, or zero on Windows). Set all timestamps
   (atime, mtime and ctime) to the latest modification time of any source.
   An explicit `--root-time` still overrides these timestamps.

Only the source paths themselves are considered for the timestamp fallback,
their descendants are *not* searched.

### Virtual Block Size

The concept of "virtual block size" is useful when thinking about
the resource requirements of a file system image. `mkdwarfs` already
allows you to choose very large block sizes. While this is helpful
for high compression ratios, it also increases the CPU and memory
requirements when accessing files in the file system. For example,
reading a 1,000 byte file from a DwarFS image with a block size of
16 MiB will require decompressing *at least* one full 16 MiB block.
If the file is split across two blocks, *both* blocks will have to be
decompressed. These blocks will end up in the cache, in case they
are needed for subsequent reads, but if this is the only file you're
going to read, that is a lot of wasted effort.

Usually, you won't really notice this, as decompression is *really*
fast. However, if you're doing a lot of random reads of (small) files
that are spread across a large number of blocks and these blocks don't
fit into the cache, you will notice a significant slowdown, as the
same blocks will have to be decompressed over and over again.

So far, this is quite straightforward. It gets more interesting when
you start to also use `--max-lookback-blocks` when building a DwarFS
image. This option, while tempting to use to get better compression,
will increase the "virtual" size of file system blocks. Specifying
`--max-lookback-blocks=4` means that each file can potentially refer
to chunks of data in up to 4 blocks, even if it is itself much smaller
than a single block. Combining this with a block size of 16 MiB means
that each file access will potentially require decompressing up to
64 MiB of data. This is the "virtual block size" of the file system.
So, while a combination of `-S26 -B16` may look quite innocent, it
actually produces a file system with a virtual block size of 1 GiB,
meaning a single file access can potentially completely exhaust the
cache.

So please keep this concept in mind when choosing the options to build
your file system image. Something like `-S26 -B16` *may* be totally
fine if you have plenty of RAM and your primary goal is for the image
to be as small as possible. However, if you want a file system image
that is optimized for random access speed, you should stick to smaller
(virtual) block sizes.

Also keep in mind that you cannot change the virtual block size of an
existing file system image. While you can change the physical block
size using `--change-block-size`, e.g. go from 16 MiB to 1 MiB, the
virtual block size will remain the same since a file can still refer
to data in all of the 16 blocks that the original 16 MiB block was
split into. The resulting file system will be very similar to one that
was built with a block size of 1 MiB and 16 blocks of lookback.

### Building Images with Millions of Files

There are two things worth checking before starting an image build over a very
large number of input files.

First, run `--estimate-compression-memory` with the options you intend to use.
With a large block size and an aggressive compression algorithm this can be
gigabytes *per worker thread*, which can easily dominate everything else:

    $ mkdwarfs --estimate-compression-memory -S30 \
               -C lzma:level=9:extreme:dict_size=30
    lzma [level=9, dict_size=30, extreme] will use up to 11.5 GiB per worker
    thread to compress 1 GiB blocks

Second, per-entry memory, which `mkdwarfs` mostly builds during the scanning
phase of the build, and most of which is retained until the end of the build.
This depends heavily on the input: measured over three very different data
sets, it ranged from 42 to 182 bytes per file after scanning, and 35 to 84
bytes per file of steady-state storage during segmentation. Highly redundant
inputs are much cheaper than mostly unique ones, because duplicate files
occupy extremely little extra memory.

The things that help reduce memory usage are:

- Reduce the number of compression worker threads (`-N`) or pick a cheaper
  compression algorithm. Or build in two passes, using a cheap algorithm
  first and `--recompress` with a more expensive one afterwards.
  See [Two-Pass Builds](#two-pass-builds) for details.

- Don't compress metadata at all (`--metadata-compression=null`). The metadata
  block can get quite large, up to several gigabytes when the input contains
  100 million files or more. Not only does this use a lot of memory during
  compression, it also prevents the metadata from simply being mapped into
  memory when the file system is mounted. Instead, it has to be decompressed
  and stored in memory, which is bad for both performance and memory usage.
  Even uncompressed metadata is already packed quite well, so the savings
  from compressing it are often not worth the cost in memory and performance,
  especially with large numbers of files.

- Use `--order=similarity` instead of the default `nilsimsa` ordering. This
  saves 28 bytes per unique file, which can be significant. It also generally
  faster, uses less memory for sorting, and usually costs relatively little
  in terms of compression ratio. On the `wiki` data set, for example, it
  reduced peak memory by 12% while only making the image about 1% larger.

- Normalize your input. `--set-time` (or not using `--keep-all-times`) can
  save a significant amount of memory. `--chmod=norm`, `--set-owner`, and
  `--set-group` can also help, but to a lesser extent.

- Keep the [virtual block size](#virtual-block-size) moderate. `-S26 -B16`
  needs a gigabyte of uncompressed block data in the segmenter, regardless
  of how that gigabyte is split between block size and lookback.

- Be aware that with `--categorize`, a separate segmenter runs per category,
  each holding its own state and blocks. These segmenters can use different
  configurations, but by default the virtual block size can easily multiply
  by up to `--num-segmenter-workers`.

- If it's resident memory you need to bring down rather than allocated
  memory, tuning the allocator to release pages eagerly is worth a try.
  See [Returning Memory to the System](#returning-memory-to-the-system)
  for details.

What will most likely *not* help is `--no-dedupe`. Deduplication usually pays
for itself, and turning it off means every duplicate file has to be tracked
individually instead. Even on an input with almost no duplicates, `--no-dedupe`
saved less than 4% of peak memory.

See [MEMORY USAGE](#memory-usage) for more details.

## FILTER RULES

The filter rules have been inspired by the `rsync` utility. These
look very similar, though there are differences. These rules are quite
powerful, yet they're somewhat hard to get used to.

There are only 3 different kinds of rules:

- `+ `*pattern*:
  An "include" rule.

- `- `*pattern*:
  An "exclude" rule.

- `. `*file*:
  A merge file rule. Rules are read (recursively) from the
  specified file.

Ultimately, only include and exclude rules remain in the rule set
as file rules are merged in at the place where they occur.

The most important rule to remember when building a rule set is that
all rules are applied strictly in order and processing stops at the
first matching rule. If no rules match, the default is to include the
entry.

Patterns can be anchored or floating. Anchored patterns are patterns
that start with a `/`. These patterns match relative to the file
system root (i.e. the `--input` path). Floating patterns match in
any directory in the hierarchy.

Patterns ending with a `/` only match directories. All other patterns
only match non-directories.

Note that regardless of the preferred native directory separator,
filter rules will always use UNIX-style directory separators (`/`).

Patterns support `?` and `*` wildcards matching a single character
and any number of characters, respectively. These patterns don't match
across directory separators (`/`).

Patterns also support the `**` globstar wildcard, which matches across
directory separators. A `**/` at the start of the pattern or immediately
after a `/` matches zero or more complete directory components.

Patterns also support character classes (`[avt]`), ranges (`[a-h]`),
and complementation (`[!a-h]`). Wildcards and character classes operate on
Unicode code points.

Here's an exemplary rule set:

```
+ File/Spec/[EM]*.pm
- unicore/**.pl
+ *.pl
- *
```

This set of rules will include all files matching `File/Spec/[EM]*.pm`
anywhere in the hierarchy. It will also include all `*.pl` files, except
for those anywhere below a `unicore` directory. The last rule excludes
all other files.

This will likely leave a lot of empty directories around, but these can
be removed using `--remove-empty-dirs`.

You can use the `--debug-filter` option to show the sets of included
and excluded files without building an actual file system.

## INPUT LIST FORMATS

### plain

A plain list of file paths. This retains the semantics of the `--input-list`
option before supporting multiple formats.

If the paths in the description are absolute, `--input` must be an absolute
path that is a prefix to all absolute paths in the file. If `--input` is
omitted, the absolute path to the current directory will be used. Any absolute
paths in the file for which the `--input` path is not a prefix will be ignored
with an error message.

### gen\_init\_cpio

This accepts the Linux `usr/gen_init_cpio` textual listing format. Its names
are logical paths in the output image. A relative physical file location in
a `file` record is resolved as described for the `--input-list` option.
Absolute file locations are used verbatim. For example:

```text
# A tiny initramfs tree
dir /etc 0755 0 0
file /etc/config staging/config 0644 0 0 /etc/config.copy
slink /etc/active config 0777 0 0
dir /dev 0755 0 0
nod /dev/null 0666 0 0 c 1 3
dir /run 0755 0 0
pipe /run/fifo 0600 0 0
sock /run/socket 0600 0 0
```

The `file`, `dir`, `nod`, `slink`, `pipe` and `sock` records are supported,
as are extra hardlink names on `file` records and `${NAME}` substitutions in
physical file locations. Modes are octal. UID, GID and device numbers are
decimal. The format uses whitespace-separated fields, so paths and targets
cannot contain whitespace. Symlink targets are stored verbatim, even when
`--dereference` is enabled. Parent directories must be defined before their
children. Missing parents and duplicate definitions are errors. For the image
root, an initial `dir /` record may specify permissions, UID, and GID.
When absent, a synthetic root directory will be created. Explicit `--root-*`
options take precedence.

An explicit `file` record reads the referenced source as a regular file,
following a source symlink even without `--dereference`. Explicit `slink`
records always create symlinks.

Synthetic entries, including a synthetic image root, use the default time
provided by `--synthetic-time`. Regular files preserve the timestamps of
their physical sources.

### jsonl

This accepts one JSON object per line. Each object describes one entry in the
output filesystem. Empty lines are ignored. Entries are processed in order,
so parent directories and hardlink targets must already exist. An initial
`dir` entry with path `/` or `.` can define root attributes. Otherwise, a
synthetic root is created. For example:

```json
{"type":"dir","path":"etc"}
{"type":"dir","path":"etc/my app","mode":"0755","uid":0,"gid":0}
{"type":"file","path":"etc/my app/config file","source":"config file","mtime":[1762941600,123456789],"aliases":["etc/my app/config backup"]}
{"type":"hardlink","path":"etc/my app/another copy","target":"etc/my app/config backup"}
{"type":"symlink","path":"etc/my app/active","target":"config file"}
{"type":"dir","path":"dev"}
{"type":"char","path":"dev/null","major":1,"minor":3,"mode":"0666"}
{"type":"block","path":"dev/loop0","major":7,"minor":0}
{"type":"fifo","path":"fifo"}
{"type":"socket","path":"socket"}
```

Every object requires `type` and `path`. Supported types are `dir`, `file`,
`hardlink`, `symlink`, `char`, `block`, `fifo`, and `socket`. A `file` requires
`source`, the location of an existing regular file. Relative source paths are
resolved against `--input` (or the current directory). Absolute source
paths are used verbatim. Source symlinks are followed. The optional `aliases`
array adds hardlink names to that file. A `hardlink` requires `target`, the
path of an earlier regular file or hardlink. A `symlink` also requires
`target`. Both `char` and `block` require `major` and `minor`. Device
numbers, UIDs, and GIDs are non-negative integers.

The optional `mode`, `uid`, and `gid` fields override the corresponding
attributes. `mode` is a string containing octal permissions, such as
`"0644"`. The optional `atime`, `mtime`, and `ctime` fields override timestamps.
Each timestamp accepts integer Unix seconds, floating-point Unix seconds,
`[seconds, nanoseconds]`, or a string in one of the formats described for
`--set-time` (except for `now`). Decimal strings and the two-integer array
form allow exact nanosecond values without floating-point rounding. Pre-epoch
values cannot be stored in the filesystem and are not supported.
To store atime and ctime, use `--keep-all-times`. To retain subsecond
timestamps, set `--time-resolution` to the desired resolution.

Attributes may be omitted to preserve values from a physical source, or to
use the defaults for synthetic entries. Hardlink records cannot override
attributes.

Paths and targets may contain whitespace or escaped characters, including
newlines. Logical paths are relative to the image root. A leading `/` is
allowed. Invalid paths, unrecognized fields, duplicate JSON keys, and values
of the wrong type are errors. Records cannot span multiple lines.

## INTERNAL OPERATION

Internally, `mkdwarfs` runs in two completely separate phases. The first
phase is scanning the input data, the second phase is building the file
system. Both phases try to do as little work as possible, and try to run
as much of the remaining work as possible in parallel, while still making
sure that the file system images produced are reproducible (see the
`--order` option documentation for details on reproducible images).

### Scanning

The scanning process is driven by the main thread which traverses the
input directory recursively and builds an internal representation of the
directory structure. Traversal is breadth-first and single-threaded.
Filter rules as specified by `--filter` are handled immediately during
traversal.

When a regular file is discovered, its hardlink count is checked and
if greater than one, its inode is looked up in a hardlink cache. Another
lookup is performed to see if this is the first file/inode of a particular
size. If it's the first file, we just keep track of the file. If it's not
the first file, we add a job to a pool of `--num-scanner-workers` worker
threads to compute a hash of the file. We also add a hash-computing
job for the first file we found with this size earlier. These hashes will
then be used for de-duplicating files. If `--order` is set to one of the
similarity order modes, for each unique file, a further job is added to
the pool to compute a similarity hash. This happens immediately for each
inode of a unique size, but it is guaranteed that duplicates don't trigger
another similarity hash scan (the implementation for this is actually a bit
tricky).

Once all file contents have been scanned by the worker threads, all
unique files will be assigned an internal inode number.

This behaviour can be customized. When using `--no-dedupe`,
de-duplication is completely disabled. Using `--max-similarity-size`,
it is possible to prevent computation of similarity hashes for huge
files. These huge files will then be stored separately before all other
files in the image.

### Building

Building the filesystem image uses a `--num-workers` separate threads.

If `nilsimsa` ordering is selected, the ordering algorithm runs in its
own thread and continuously emits file inodes. These will be picked up
by the segmenter thread, which scans the inode contents using a cyclic
hash and determines overlapping segments between previously written
data and new incoming data. The segmenter will look at up to
`--max-lookback-blocks` previous filesystem blocks to find overlaps.

Once the segmenter has produced enough data to fill a filesystem
block, the block is added to a queue where from which the blocks
will be picked up by a pool of `--num-workers` worker threads whose
only job is to compress the block using the `--compression` algorithm.

Blocks that have been compressed will be added to the next queue,
in the original order, and will be picked up by the filesystem writer
thread that will ultimately produce the final filesystem image.

When all data has been segmented, the filesystem metadata is being
finalized and frozen into a compact representation. If metadata
compression is enabled, the metadata is sent to the worker thread
pool for compression.

When using different ordering schemes, the file inodes will be
either sorted upfront, or just sent to the segmenter in the order
in which they were discovered.

### Nilsimsa Ordering

Nilsimsa ordering uses a deterministic approximation to greedy nearest-neighbour
ordering in Hamming space. Identical fingerprints are grouped first. The unique
fingerprints are sorted by several fixed, pseudorandom bit projections. At each
step, the closest remaining entries in each sorted projection are considered as
candidates, scored using the full 256-bit Hamming distance with canonical rank
as tie-breaker. The final 256 entries are searched exhaustively.

- `level` (1–3, default 1) selects the defaults for `passes` and `window`, and
  the budgets for memory and time used to adjust these defaults for very large
  inputs. Compression levels 8 and 9 use levels 2 and 3, respectively. All
  other compression levels use level 1.

- `passes` (1–32) sets the number of projections. More projections increase
  memory use and candidate diversity.

- `window` (1–128) sets the number of entries examined on each side of the
  current fingerprint, in each projection. Increasing the window costs time
  but does not increase projection storage.

- `seed` (unsigned 64-bit integer, default 0) selects the seed for the random
  number generator used to generate the projection sequence. Changing the seed
  can produce different orderings, but the same seed will always produce the
  same ordering.

Unless `passes` and `window` are set explicitly, they are determined by the
level and the number of distinct fingerprints:

| level | `passes` | `window` | memory budget | work budget |
|------:|---------:|---------:|--------------:|------------:|
|     1 |        8 |       24 |       256 MiB |          4G |
|     2 |       16 |       24 |       512 MiB |          8G |
|     3 |       32 |      128 |         1 GiB |         24G |

`passes` is reduced if the projections would otherwise need more memory than
the budget. `window` is reduced if the work, i.e. the estimated number of
candidate comparisons, would exceed the budget. Neither is reduced below 4
`passes` and a `window` of 8, though, as the ordering would get much worse.
Up to a few million distinct fingerprints, the defaults are used. If only one
of `passes` and `window` is set explicitly, the other one is still determined
automatically by the level.

For example, `--order=nilsimsa:passes=24:window=32` searches more candidates
for potentially better compression. The deprecated `max-children` and
`max-cluster-size` options are accepted for compatibility but ignored with a
warning. They will be removed in a future release.

For fixed `passes` and `window`, run-time is O(n log n), where n is the number
of distinct fingerprints. The storage is approximately `bit_width(n) + 3.5` bits
per rank per projection, plus the directory and allocation rounding.
Ordering is single-threaded per category.

## MEMORY USAGE

Building a DwarFS image needs memory in two fundamentally different ways,
and it helps to keep them apart when trying to work out why `mkdwarfs` is
using more memory than expected.

- **Per-entry memory** scales with the *number of entries* in the input.
  It is built up while scanning, and most of it stays allocated until the
  image has been written. There is no option to bound it — it is what it
  is for a given input and set of features.

- **Segmenting and compression memory** scales with the *configuration*:
  block size, lookback, number of worker threads and, above all, the
  compression algorithm. It is essentially independent of how many files
  there are, but it can easily reach tens of gigabytes with aggressive
  compression settings.

The `-L` option only bounds part of the second category, which is why you
will routinely see `mkdwarfs` use far more memory than the value passed to
that option. Which of the two dominates depends entirely on your input and
your options: for a few hundred thousand files with expensive compression,
the compressors will dominate; for tens of millions of files, the per-entry
data will eventually take over.

### Per-Entry Memory

All file system data collected while scanning is kept in tightly bit-packed
vectors since the 0.16.0 release. Each field is stored in its own array,
packed to the minimum number of bits needed for the values it actually holds.
A field that is never set, or that always holds a zero value, occupies no
space at all. Names are stored once, globally, as individual path components,
and each entry only stores an index into that table. That table itself is
compressed once scanning has finished, and will typically use far less memory
than the `ls -R` output of the input directory.

Modes, owners, groups, devices and symlink targets are pooled in the same way,
so, for example, with 8 owners across the input, only 3 bits are needed per
entry to store the owner.

How much this ends up costing per file depends mostly on your input. Here are
three examples, all built with `-l9`, but with compression itself disabled:

    -----------|------------|------------|----------|----------|----------
     Data Set  |      Files |     Inodes |  Storage | Per File | Peak Mem
    -----------|------------|------------|----------|----------|----------
     perl      |  1,927,501 |    144,675 |   77 MiB |     42 B |  220 MiB
     debian    |    244,236 |    219,699 |   36 MiB |    156 B |  165 MiB
     wiki      | 14,257,665 | 12,431,814 | 2471 MiB |    182 B |  2.7 GiB
    -----------|------------|------------|----------|----------|----------

"Peak Mem" is the largest amount of memory allocated by `mkdwarfs` at any
point in the build. Resident memory can differ from this, depending on how
eagerly the allocator returns pages and on how much the kernel decides to
swap out allocated pages. See
[Returning Memory to the System](#returning-memory-to-the-system) for details.

A note on the terminology: an "inode" in the DwarFS sense is a unique file.
Identical files share the same "inode" in storage. This does not mean the
files are actually hardlinked together, but they share everything about
their content (e.g. content hashes, similarity data, and fragments).

The `perl` data set is a collection of more than 1000 Perl installations,
and is extremely redundant. The `debian` data set is a Debian live root file
system, with multiple owners, groups and modes, and a large number of symlinks.
The `wiki` data set is a Wikipedia dump in which almost every file is unique
and has a long, distinct name.

"Storage" is all the collected entry data at the end of scanning. Part of
this storage will be compressed (e.g. path components) or even disposed of
(e.g. hashes, similarity info) before segmenting starts. So the steady-state
entry storage at the start of segmenting is typically smaller. It grows
during segmenting as the segmenter finds chunks of duplicate data and needs
to store these chunks in memory.

    -----------|----------|----------|----------|----------
     Data Set  | Start of segmenting |  End of Segmenting
               |  Storage | Per File |  Storage | Per File
    -----------|----------|----------|----------|----------
     perl      |   65 MiB |     35 B |   75 MiB |     41 B
     debian    |   16 MiB |     69 B |   18 MiB |     77 B
     wiki      | 1136 MiB |     84 B | 1226 MiB |     90 B
    -----------|----------|----------|----------|----------

The three-fold spread between the `perl` and `wiki` data sets comes almost
entirely from redundancy and names: the `perl` tree de-duplicates 1.93 million
files down to 144,675 inodes, so the amount of per-inode data is an order of
magnitude smaller than it would be without de-duplication. Also, the 1.93
million input files share just 10,827 distinct path components. The `wiki`
tree, at the other extreme, has almost no duplicates, and 14.26 million
distinct names.

As mentioned above, all three runs above were made with compression disabled,
so that the figures represent a baseline on top of which compression memory
usage will have to be added. See
[Segmenting and Compression Memory](#segmenting-and-compression-memory) for
details.

### Where the Peak Is

Memory does not grow monotonically over a build. It rises throughout
scanning, typically reaches its maximum when inodes are finalized, then
declines to reach a steady state during segmenting, where memory usage
is often dominated by the compression algorithm. Data that is only needed
for one phase is released as soon as possible. Here's an example for the
`wiki` dataset:

    ------------------------------|------------
     Phase                        |  Allocated
    ------------------------------|------------
     scanning                     |   2.58 GiB
     freezing entries             |   2.53 GiB
     finalizing inodes            |   2.72 GiB
     compressing path components  |   2.28 GiB
     freezing inodes              |   1.71 GiB
     ordering                     |   2.18 GiB
     segmenting                   |   1.57 GiB
     building metadata            |   2.02 GiB
    ------------------------------|------------

Three things are alive only temporarily and are worth knowing about:

- **File digests and the tables used to find duplicates**, which are alive
  at the same time as the full entry storage and are released once inodes
  have been finalized. On `wiki` these were about 660 MiB.

- **Similarity hashes**, which are built during scanning and released as
  soon as ordering is done, along with the working memory the `nilsimsa`
  clustering needs. On `wiki` the hashes were 379 MiB and the clustering
  added a further 481 MiB on top, about 40 bytes per inode.

- **Metadata**, which is built at the very end before being frozen and
  written out. Some of the data can be taken directly from the entry storage,
  but other parts need to be built from scratch. On `wiki` that was 272 MiB
  of intermediate structures plus the final 582 MiB frozen metadata block,
  around 63 bytes per file.

### De-duplication and Ordering

Deduplication is very often a net *saving*, and turning it off with
`--no-dedupe` can cost you a lot of memory if at least some of the input is
redundant. Files are only hashed when another file of the same size has
been seen, and the lookup tables are keyed by size, by (size, start hash)
and by digest index rather than by file, so they typically stay smaller
than one entry per file. More importantly, duplicate files never become
inodes, and it is the per-inode data (similarity hashes, fragments, chunks)
that often dominates.

Turning de-duplication off does not simply remove the cost of storing
digests, because every file then has to be tracked individually instead.
On the `wiki` data set, which is close to the worst case for de-duplication
in that only about 13% of the files are duplicates, `--no-dedupe` still
required 499 MiB for its own per-file table, against roughly 660 MiB for
the digests and lookup tables needed for full de-duplication. That's a
saving of less than 6% of peak memory, in exchange for giving up 1.8
million duplicate files that were found otherwise.

On a redundant input, that trade off is much worse. Turning de-duplication
off for `perl` takes it from 144,675 inodes to 1,925,061, and as a result
the total storage used at the end of scanning rises from 77 MiB to 199 MiB.
So, use `--no-dedupe` because you *know* there are no duplicates and want
the speed, not to save memory.

Similarity ordering is the larger and more predictable lever. The default
`nilsimsa` ordering stores 32 bytes per inode and needs substantial working
memory for clustering. `similarity` stores 4 bytes per inode and needs no
clustering step at all. On the `wiki` data set that is 379 MiB against
47 MiB, plus a further 481 MiB of clustering working memory against almost
no memory needed for `similarity` ordering. `--order=none`, `--order=path`,
or `--order=revpath` save a bit more, but may cost even more in compression
ratio.

The similarity hashes are released as soon as ordering has finished, so they
are not carried through the rest of the build.

Switching from `nilsimsa` to `similarity` can cost compression ratio, but
how much exactly depends on the input.

    ---------|----------|----------|----------|----------|--------|-------
     Dataset |      nilsimsa       |     similarity      |  Peak  | Image
             | End Scan |   Peak   | End Scan |   Peak   | Memory | Size
    ---------|----------|----------|----------|----------|--------|-------
     perl    |   77 MiB |  220 MiB |   73 MiB |  212 MiB |  -3.7% | +1.2%
     debian  |   36 MiB |  165 MiB |   30 MiB |  154 MiB |  -6.7% | +0.6%
     wiki    | 2471 MiB | 2788 MiB | 2137 MiB | 2454 MiB | -12.0% | +0.9%
    ---------|----------|----------|----------|----------|--------|-------

So on `wiki`, `similarity` ordering cuts peak memory by 12% and costs less
than 1% in image size. Segmentation savings drop quite a bit: on `wiki`,
for example, from 17.98 GiB to 16.33 GiB. While most of that is recovered
by block compression, segmentation savings are still worth having, as they
reduce the amount of data that needs to be decompressed and held in memory
when reading from the image.

### Segmenting and Compression Memory

Each segmenter keeps a table of cyclic hash offsets and a bloom filter for
each of the `-B` blocks it can look back into, plus a global bloom filter
if `-B` is greater than 1. `mkdwarfs` logs an estimate for the amount of
memory used by a segmenter at `--log-level=verbose`, e.g.:

    segmenter will use up to 671.9 KiB

These tables are typically small compared to the block data itself. The
segmenter has to hold on to `--max-lookback-blocks` blocks of *uncompressed*
data, so the dominant term is the block size times the lookback, i.e. the
[virtual block size](#virtual-block-size) of the image. That makes virtual
block size the more useful parameter to reason about rather than `-S` and `-B`
individually.

    ---------------|--------------|---------------|------------
     Options       | Virtual Size | Lookup Tables | Block Data
    ---------------|--------------|---------------|------------
     -S24 -B1      |       16 MiB |       672 KiB |     16 MiB
     -S22 -B4      |       16 MiB |       927 KiB |     16 MiB
     -S26 -B1      |       64 MiB |       2.6 MiB |     64 MiB
     -S24 -B4      |       64 MiB |       3.6 MiB |     64 MiB
     -S30 -B1      |     1024 MiB |        42 MiB |   1024 MiB
     -S26 -B16     |     1024 MiB |       106 MiB |   1024 MiB
     -S24 -B64     |     1024 MiB |       298 MiB |   1024 MiB
    ---------------|--------------|---------------|------------

At a constant virtual block size, segmenter memory is roughly constant, and
it is the block data that dominates. The lookup tables do grow as `-B`
increases, because each lookback block gets its own local bloom filter in
addition to the global one. Up to around `-B16` this is a few per cent of
the total and can probably be ignored.

The lookup table figures assume a `--window-size` of 12 and `--window-step`
of 3; each decrement of `--window-size` and each increment of `--window-step`
double the size of the lookup tables.

Categorization multiplies all of this. There is one segmenter per category,
each with its own blocks, and up to `--num-segmenter-workers` segmenters can
be live at once. Adding `--categorize` took the `debian` data set from one
segmenter to 17 and its peak memory usage from 165 MiB to 1.21 GiB.

Compression is where memory usage can get genuinely extreme. Use
`--estimate-compression-memory` with the `-S` and `-C` options you
intend to use:

    $ mkdwarfs --estimate-compression-memory -S28 -C lzma:level=9
    lzma [level=9] will use up to 929.1 MiB per worker thread to compress
    256 MiB blocks

    $ mkdwarfs --estimate-compression-memory -S30 \
               -C lzma:level=9:extreme:dict_size=30
    lzma [level=9, dict_size=30, extreme] will use up to 11.5 GiB per worker
    thread to compress 1 GiB blocks

    $ mkdwarfs --estimate-compression-memory -S30 \
               -C brotli:quality=11:lgwin=30
    brotli [quality=11, lgwin=30] will use up to 11.26 GiB per worker thread
    to compress 1 GiB blocks

That figure is *per worker thread*, so with the default number of workers
on a large machine it is easily hundreds of gigabytes. If compression memory
is your bottleneck, reducing `-N` or choosing a cheaper algorithm will help,
as will a smaller block size. The [two-pass build](#two-pass-builds) described
below is a way to sidestep that problem.

### Measuring Memory Usage

Per-entry memory is mostly linear in the number of entries, so one possible
way to find out what your data set needs is to run `mkdwarfs` over a
representative subset, e.g. a subtree, and scale the result up. Bit widths
grow logarithmically with the number of entries and with the number of
distinct values per field, so extrapolating this way will slightly
underestimate the real figure, but probably not by much. Be aware that a
subset may not be representative in terms of duplicate files, which as shown
above can make a large difference.

A dry run that skips reading file data altogether is much faster, and still
gives a good estimate of the per-entry cost:

    mkdwarfs -i /path/dir -o /dev/null --hollow --no-dedupe \
             --order=none -C null --log-level=verbose

Because it never reads any file data, such a run can neither de-duplicate
nor compute similarity hashes, so it measures the entry storage but not the
digests or the hashes. Add roughly 32 bytes per inode for `nilsimsa`
ordering and, from the `wiki` measurements, around 50 bytes per file for
de-duplication. On `wiki` the dry run peaked at 2.00 GiB against 2.72 GiB
for the proper run.

Running with `--log-level=verbose` prints a breakdown of where the per-entry
memory goes at several points during the build, which is worth a look if you
want to understand which of your options actually make a difference. See also
[dwarfs-env(7)](dwarfs-env.md) for the `DWARFS_LOG_MEMORY_USAGE` environment
variable, which enables process memory usage logging.

### Returning Memory to the System

`mkdwarfs` frees large amounts of memory at several points during the build,
but that memory isn't necessarily returned to the operating system immediately.

Builds using `jemalloc`, e.g. the static release binaries, can be configured
to release memory eagerly, at the expense of a slight performance hit, by
setting `MALLOC_CONF` in the environment:

    MALLOC_CONF="background_thread:true,dirty_decay_ms:0,muzzy_decay_ms:0"

On the `wiki` dataset, this reduced peak resident memory from 3.19 GiB to
2.28 GiB, a saving of 29%, and average resident memory over the whole build
from 1.71 GiB to 1.22 GiB. Peak *allocated* memory was 2.72 GiB either way.
This does not make `mkdwarfs` use less memory, it just hands unused memory
back sooner. Returning memory eagerly is not free in terms of CPU time, but
`mkdwarfs` is usually I/O-bound, so the performance hit is often negligible.

Resident memory can also be lower than allocated memory, because much of the
data `mkdwarfs` collects during a run is stored in append-only containers that
allocate memory in chunks that are large enough for the kernel to consider
swapping them out if they're unused for a long time. This can happen both
during scanning and segmenting. On the `wiki` data set, more than 1.5 GiB was
swapped out at times. Even with eager release, this only dropped to 1.25 GiB.

### Reducing Memory Usage

Check `--estimate-compression-memory` first. It can easily be the single most
expensive part of the build in terms of memory, and no amount of tuning other
options will make a difference in comparison.

After that, check the [virtual block size](#virtual-block-size), i.e. `-S`
times `-B`, since each segmenter has to hold that much uncompressed block
data in memory.

For per-entry memory, in rough order of how much they save:

- `--order=similarity` instead of the default `nilsimsa` ordering saves 28
  bytes per inode and avoids the extra memory for clustering, usually at a
  moderate cost in compression ratio. `--order=none` or `--order=path` save
  a little more, though at a much larger cost.

- `--set-time` removes the timestamp column, which was between 2% and 11% of
  the storage at the end of scanning across the data sets measured above.

- `--set-owner`, `--set-group` and `--chmod=norm` remove or narrow the
  owner, group and mode columns. These are worth very little in practice,
  though. Even on a full Debian root with 15 distinct owners and 25 distinct
  groups, all three columns together used less than 20 KiB.

### Two-Pass Builds

Since compression can easily be the largest single consumer of memory, and
since `-L` doesn't bound it while building an image from input files, it can
be worth splitting the build into two passes:

    mkdwarfs -i /path/dir -o tmp.dwarfs -l9 -C zstd:level=11
    mkdwarfs -i tmp.dwarfs -o final.dwarfs --recompress -C lzma:level=9 -L 8g

The first pass uses a cheap, fast compression algorithm, which keeps
compression memory small and leaves as much memory as possible for the
per-entry data and the segmenter. The second pass then recompresses the
image with the algorithm you actually want, and because `-L` *does* account
for compressor memory when recompressing, you can bound it properly.

There are two other benefits: the first pass is likely considerably faster,
and you can inspect the intermediate image before spending a lot of CPU time
on compression. The obvious downside is that it needs a lot more disk space.

### Limitations

Most of the features that distinguish DwarFS from other read-only file
systems — global file de-duplication, similarity ordering, segmentation
and de-duplication within file content — need a global view of the input,
and so does building the metadata. There is currently no streaming or
constant-memory mode, and the full metadata has to be built in memory
before it can be frozen and written out. This puts a hard floor under
the memory needed to build an image, mostly proportional to the number
of entries.

If your input is large enough that this floor becomes a problem, the only
workaround at the moment is to split the input across several images and
mount them separately.

## AUTHOR

Written by Marcus Holland-Moritz.

## COPYRIGHT

Copyright (C) Marcus Holland-Moritz.

## SEE ALSO

[dwarfs(1)](dwarfs.md), [dwarfsextract(1)](dwarfsextract.md), [dwarfsck(1)](dwarfsck.md), [dwarfs-format(5)](dwarfs-format.md), [dwarfs-env(7)](dwarfs-env.md)

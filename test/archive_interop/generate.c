/* SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz */
/* SPDX-License-Identifier: MIT */

#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>

static void check(struct archive* a, int result) {
  if (result < ARCHIVE_OK) {
    fprintf(stderr, "%s\n", archive_error_string(a));
    exit(EXIT_FAILURE);
  }
}

int main(int argc, char** argv) {
  static const char* names[] = {
      "dir", "subdir", "subdir/test.txt", "dir/link.txt", "link.txt"};
  static const char* targets[] = {
      NULL, NULL, NULL, "../subdir/test.txt", "subdir/test.txt"};
  static const int modes[] = {
      AE_IFDIR | 0755, AE_IFDIR | 0755, AE_IFREG | 0644,
      AE_IFLNK | 0777, AE_IFLNK | 0777};

  if (argc != 3 && argc != 4) {
    fprintf(stderr, "usage: %s format output [options]\n", argv[0]);
    return EXIT_FAILURE;
  }

  struct archive* a = archive_write_new();
  check(a, archive_write_set_format_by_name(a, argv[1]));

  if (argc == 4) {
    check(a, archive_write_set_options(a, argv[3]));
  }

  check(a, archive_write_set_bytes_in_last_block(a, 1));
  check(a, archive_write_open_filename(a, argv[2]));

  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
    struct archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, names[i]);
    archive_entry_set_mode(e, modes[i]);
    archive_entry_set_uid(e, 0);
    archive_entry_set_gid(e, 0);
    archive_entry_set_ino(e, i + 1);
    archive_entry_set_nlink(e, 1);
    archive_entry_set_mtime(e, 1700000000, 0);
    archive_entry_set_size(e, i == 2 ? 5 : 0);

    if (targets[i]) {
      archive_entry_set_symlink(e, targets[i]);
    }

    check(a, archive_write_header(a, e));

    if (i == 2 && archive_write_data(a, "test\n", 5) != 5) {
      fprintf(stderr, "failed to write fixture file\n");
      return EXIT_FAILURE;
    }

    check(a, archive_write_finish_entry(a));
    archive_entry_free(e);
  }

  check(a, archive_write_close(a));
  return archive_write_free(a) == ARCHIVE_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}

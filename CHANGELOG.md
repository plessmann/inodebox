# Release notes

## 0.1.0 (2026-12-28)

First release.

inodebox helps when a file system with a fixed number of inodes, such as ext4, runs out of them. It moves directories with very many files, such as `vendor`, `node_modules` or `releases`, into one btrfs image file, the box. Each directory stays available at its original path and uses only one inode on the host.

### Commands

- `scan` finds directories that use many inodes.
- `suggest` measures directories and suggests a box size.
- `init` creates the box, with 2G by default. `init auto` uses the suggested size, `--sparse` does not reserve the space in advance.
- `add` moves directories into the box, `remove` moves them back.
- `grow` enlarges the box while it is mounted.
- `status` shows the usage, the directories in the box and the number of inodes saved. It also works without root.

### Safety

- The original is deleted only after the copy has been verified by checksum and mounted.
- After an interruption, running the same command again continues the work.
- System directories, nested mount points and boxes that are too small are refused.
- All mounts are stored in `/etc/fstab` and come back after a reboot. The system still boots if the box is missing.

### Other

- Written in C, with no dependencies beyond the C library, `rsync`, `btrfs-progs` and standard system tools.
- Transparent zstd compression in the box.
- Messages in English, German, French and Spanish.
- Manual page `inodebox(8)` in English and German.
- Debian packaging and an integration test.

### Known limits

- On ext2 and ext3, the box can only be created with `--sparse`.
- The box can grow but not shrink.
- Directories in the box are mount points: `rm -rf vendor` empties the directory but ends with "Device or resource busy".
- Backups limited to one file system, such as `rsync -x`, skip these directories.

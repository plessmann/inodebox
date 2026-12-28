# inodebox

**Out of inodes, but plenty of disk space left?** inodebox moves directories with very many small files, such as `vendor`, `node_modules` or old release builds, into one btrfs image file. They stay at the same path, but each of them uses only **one inode** on the host file system.

[Deutsche Dokumentation](README.de.md)

## The problem

File systems such as ext4 get a fixed number of inodes when they are created, and every file and directory needs one. PHP and Node.js projects easily reach tens of thousands of files each. Once the inodes are used up, you get "No space left on device", even if `df -h` still shows free space (`df -i` shows the real reason). The number cannot be raised later without enlarging or recreating the file system.

## What inodebox does

```
$ sudo inodebox add /var/www/shop/vendor
/var/www/shop/vendor: copying and verifying 11185 inodes, 97.4M ...
/var/www/shop/vendor: done, 11184 inodes freed on the host.

$ inodebox status
Box:         161M used of 512M, 351M free
Host inodes: 234788 of 16777216 used, 16542428 free
Saved:       11181 inodes
     11185  /var/www/shop/vendor
```

- **Same paths:** directories are bind-mounted back to where they were, so tools such as Composer and npm keep working.
- **Careful with your data:** the original is deleted only after the copy has been verified by checksum and mounted. If a run is interrupted, run the same command again.
- **Survives reboots:** all mounts are stored in `/etc/fstab`. The system still boots if the box is missing.
- **Reversible:** `inodebox remove` moves a directory back.
- **Compressed:** btrfs compresses the files with zstd.
- **Small:** one C program without a daemon or a configuration file of its own.

## Install

**Debian 13, Ubuntu 24.04 and newer:** download the `.deb` package (amd64) from the [latest release](https://github.com/plessmann/inodebox/releases/latest) and install it:

    sudo apt install ./inodebox_*_amd64.deb

**Other Linux distributions:** build it from source. The kernel has to support btrfs, and the package names may differ:

    sudo apt install gcc make gettext btrfs-progs rsync
    make
    sudo make install

To build the `.deb` package yourself:

    sudo apt install build-essential debhelper gettext
    dpkg-buildpackage -us -uc -b
    sudo apt install ../inodebox_*.deb

## Usage

    inodebox scan /var/www                       # find directories that use many inodes
    sudo inodebox suggest /var/www/shop/vendor   # suggest a size for the box
    sudo inodebox init                           # create the box (2G), space is reserved
    sudo inodebox add /var/www/*/vendor          # move directories into the box
    inodebox status                              # usage and saved inodes
    sudo inodebox grow +1G                       # enlarge the box while it is mounted
    sudo inodebox remove /var/www/shop/vendor    # move a directory back

All directories share one box at `/var/lib/inodebox/box.img`. See `man inodebox` for all details.

## Good to know

- inodebox does not depend on ext4. It helps on every file system with a fixed number of inodes. On ext2 and ext3, create the box with `--sparse`, because they cannot reserve space in advance. XFS, btrfs and ZFS create inodes as needed, so they rarely run out.
- Keep a backup, and stop builds and deployments during `add` and `remove`.
- Directories in the box are mount points: `rm -rf vendor` empties the directory but ends with "Device or resource busy".
- Backups limited to one file system, such as `rsync -x`, skip these directories.
- The box can grow but not shrink. It is not meant for databases.
- Restart running containers that mount the project after `add` or `remove`.

## Development

`sudo make check` runs the integration test. It creates a test box and temporarily changes `/etc/fstab`, so use a VM or CI. It stops without changes if there is already a box.

Messages are available in English, German, French and Spanish through gettext. To add a language, create `po/<language>.po`. After changing messages, run `make update-po`.

Bug reports and pull requests are welcome.

## License

MIT, see [LICENSE](LICENSE). Copyright (c) 2026 Lars Plessmann

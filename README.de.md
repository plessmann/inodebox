# inodebox

Lagert Ordner mit sehr vielen Dateien in **eine** Image-Datei mit btrfs aus. Der Pfad bleibt gleich, auf dem Host wird pro Ordner nur noch ein Inode belegt. Das hilft auf ext4 und anderen Dateisystemen mit fester Inode-Zahl.

## Installation

**Debian 13, Ubuntu 24.04 und neuer:** Das fertige `.deb`-Paket (amd64) aus dem [neuesten Release](https://github.com/plessmann/inodebox/releases/latest) herunterladen und installieren:

    sudo apt install ./inodebox_*_amd64.deb

Oder das Paket selbst bauen:

    sudo apt install build-essential debhelper gettext
    dpkg-buildpackage -us -uc -b
    sudo apt install ../inodebox_*.deb

**Andere Linux-Distributionen:** aus dem Quellcode bauen, installiert wird nach `/usr/local`. Der Kernel muss btrfs unterstützen, und die Paketnamen können abweichen:

    sudo apt install gcc make gettext btrfs-progs rsync
    make
    sudo make install

Das Programm ist in C geschrieben und hängt nur von der C-Bibliothek ab. Zur Laufzeit ruft es `rsync`, `btrfs-progs` und Standardwerkzeuge auf.

## Benutzung

    inodebox scan /var/www                      # Inode-Fresser finden
    inodebox suggest /var/www/shop/vendor /var/www/shop/releases   # passende Größe vorschlagen
    inodebox init                               # Box mit 2G anlegen, Platz wird fest reserviert
    inodebox init 512M                          # oder Größe selbst wählen, mindestens 256M
    inodebox init auto /var/www/shop/vendor     # oder: messen und direkt in passender Größe anlegen
    inodebox add /var/www/shop/vendor           # einzelnen Ordner verschieben
    inodebox add /var/www/shop/releases         # neue Releases landen automatisch in der Box
    inodebox status                             # Belegung und eingesparte Inodes, geht auch ohne root
    inodebox grow +10G                          # im laufenden Betrieb
    inodebox remove /var/www/shop/vendor        # alles wieder zurück auf den Host
    inodebox --version                          # Version anzeigen, kurz: -v

Alle Einzelheiten stehen in der Manpage: `man inodebox`.

## Größenvorschlag

`suggest` misst Dateigrößen und Inodes (je Inode kommen 2 KiB Verwaltungsdaten dazu), nimmt das Dreifache und rundet auf die nächste Zweierpotenz auf, mindestens aber 2G, weil sich alle Projekte eine Box teilen. Von Hand sind Boxen ab 256M möglich. Ist auf dem Host zu wenig Platz, wird der Vorschlag kleiner. Gibt es schon eine Box, prüft `suggest`, ob die Ordner noch hineinpassen, und nennt sonst den passenden `grow`-Befehl.

## Vor dem ersten Einsatz

- `init` braucht rund 10 freie Inodes auf `/`. Sind gar keine mehr frei, vorher z. B. `apt clean` ausführen oder ein altes Release löschen.
- Auf ext2 und ext3 die Box mit `--sparse` anlegen, denn dort lässt sich kein Platz vorab reservieren. XFS, btrfs und ZFS legen Inodes nach Bedarf an, dort ist `inodebox` selten nötig.
- Deploys und Builds während `add` und `remove` anhalten.
- Ein Backup haben und mit einem unwichtigen Ordner beginnen.

## Was sich ändert

- Ausgelagerte Ordner sind Mountpunkte. `rm -rf vendor` leert den Ordner, meldet am Ende aber "Device or resource busy". `composer install` läuft normal.
- `mv` in die Box oder heraus kopiert, statt nur umzubenennen. Baut ein Deploy-Skript außerhalb von `releases` und verschiebt dann, ist dieser Schritt nicht mehr atomar. Der Wechsel eines `current`-Symlinks bleibt atomar.
- Hardlinks zwischen Box und Host sind nicht möglich.
- Backups mit "nur ein Dateisystem" (`rsync -x`, `tar --one-file-system`) überspringen die Ordner. Die Pfade dort zusätzlich angeben und `/var/lib/inodebox` ausschließen.
- Laufende Docker-Container, die das Projekt per Bind-Mount nutzen, nach `add` und `remove` neu starten.
- Nicht für Datenbanken gedacht.

## Verdeckte Dateien

Meldet `status` verdeckte Dateien, wurde in den Host-Ordner geschrieben, während die Box nicht eingehängt war, oder ein `remove` wurde unterbrochen (dann `remove` erneut starten). Ansehen:

    mkdir -p /run/x && mount --bind /var/www/shop /run/x && ls /run/x/vendor
    umount /run/x

## Technik

Alle Einstellungen stehen in `/etc/fstab` (Zeilen mit `x-inodebox`), die vorige Fassung in `/etc/fstab.inodebox-bak`. Beim Verschieben wird kopiert, per Prüfsumme verglichen, der Mount über den Ordner gelegt und erst dann das Original gelöscht. Ein abgebrochener Lauf wird durch erneutes Starten desselben Befehls fortgesetzt.

## Tests

`sudo make check` legt eine Test-Box an und ändert vorübergehend `/etc/fstab`. Nur in einer VM oder CI ausführen. Gibt es schon eine Box, bricht der Test ab, ohne etwas zu ändern.

## Sprache

Die Meldungen sind englisch, mit Übersetzungen auf Deutsch, Französisch und Spanisch. Die Sprache richtet sich nach der Systemeinstellung, einzeln umschalten geht mit `LC_ALL=C.UTF-8 inodebox status`. Eine weitere Sprache ist eine neue Datei `po/<Sprache>.po`.

## Lizenz

MIT, siehe [LICENSE](LICENSE). Copyright (c) 2026 Lars Plessmann

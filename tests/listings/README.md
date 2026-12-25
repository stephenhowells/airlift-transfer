Real folder listings for the FTP parser tests, byte for byte as libcurl
8.14 received them on 25 December 2026, from servers run in an orb (UTC):

- `vsftpd-list.txt`: vsftpd 3.0.5, `LIST -a` (it has no MLSD).
- `proftpd-list.txt`, `proftpd-mlsd.txt`: ProFTPD 1.3.8c, `LIST -a` and `MLSD`.
- `pure-ftpd-list.txt`, `pure-ftpd-mlsd.txt`: Pure-FTPd 1.0.50, `LIST -a` and `MLSD`.

Each lists the same folder, made by this script, so the tests can check
every server's listing against what is really there:

```sh
mkdir -p site/releases/2026-12-24 "site/A folder with spaces" "site/写真" "site/مشاريع"
cd site
head -c 18342 /dev/zero > index.html
head -c 0 /dev/zero > empty.txt
head -c 5300112 /dev/zero > "IMG 2026-12-24 18.30.15.jpg"
head -c 812 /dev/zero > "東京の写真リスト.txt"
head -c 120 /dev/zero > .env
truncate -s 4831838208 big.iso
head -c 99 /dev/zero > "  leading spaces.txt"
head -c 7 /dev/zero > "name -> arrow.txt"
ln -s releases/2026-12-24 current
ln -s missing broken-link
printf '#!/bin/sh\n' > deploy.sh && chmod 755 deploy.sh
head -c 2048 /dev/zero > old.tar.gz
touch -h -d '2026-12-24 09:12:33' * .env releases "A folder with spaces"
touch -h -d '2024-03-09 10:11:12' old.tar.gz
touch -d '2026-12-25 08:00' index.html
chmod 700 "A folder with spaces"
```

The listings of servers that can't run here (IIS, Windows CE, FileZilla
Server, Serv-U and assorted Unix servers) are in `tests/ftp_tests.cpp`,
each with where it was published.

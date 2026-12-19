# Security

GTAMOZA-VI runs on your PC only. The app and MozaVI talk over UDP on `127.0.0.1`; settings stay in
`%APPDATA%\GTA Moza Drive` and the loader's mods folder. The app does not update itself and downloads nothing.

The setup wizard writes only to the mods folder you choose (and `mods-backup` beside it): `MozaVI.asi`, `MozaVI.ini`,
and old `.asi` copies it moves out of the way.

## Reporting a problem

Please report security problems privately through
[GitHub's private vulnerability reporting](https://github.com/Relys/GTAMOZA-VI/security/advisories/new), not in a
public issue. Include the version, what you found, and how to reproduce it.

## Releases

Release builds are made by `.github/workflows/release.yml` on GitHub's runners from the tagged source, with a
`SHA256SUMS.txt`. Only download them from this repository's Releases page.

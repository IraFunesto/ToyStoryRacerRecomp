PAL 60 Hz versions: the European programs with the American (NTSC) timing.
eu/ = SLES-03398 (Es, It, Nl), frde/ = SLES-03397 (Fr, De): each holds the
version's game.toml (the base game.toml + the pal60* patches) and its data
plugin tsr_pal60.c. tools/make_pal60_kit.py makes versions/PAL60 and
versions/PAL60FrDe of the release kit from them (scripts/package_setup_release.sh).
Notes: PAL60_NOTES.md.

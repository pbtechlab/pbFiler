# macOS deployment

Preserve macOS privacy identity across builds. The production app is
`/Applications/pbFiler.app`, bundle ID `com.pbtechlab.pbFiler`, Developer ID team
`6GW827S8YG`. Finder Integration uses bundle ID
`com.pbtechlab.pbFiler.finderbridge` with the same team.

- Use `tools/install_macos_local.sh --sign` or `install-local-macos`. The scripts
  stage, sign, verify designated requirements in both directions, and back up
  the installed app before replacing it.
- Never install ad-hoc, unsigned, or incompatible-signed builds at the normal
  application path. A locked/unavailable signing key is a blocker; leave the
  installed app intact and report the actual failure.
- Never edit/reset TCC records or change privacy switches automatically. Do not
  promise the OS can never ask for a new scope or a revoked permission.
- Test/staging apps use isolated `PBFILER_DATA_DIR` profiles. Do not register
  them as default or use protected/network folders for routine QA.
- Desktop/Finder acceptance requires the signed helper and the user's explicit
  Accessibility grant. Automated routing/IPC tests do not certify real Finder
  input. See `docs/macos-finder-integration.md`.

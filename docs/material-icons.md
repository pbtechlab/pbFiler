# Material Icon Theme assets

pbFiler optionally downloads every SVG from the official **Material Icon Theme 5.39.0** npm package: **1,251 icons** (673 file icons and 578 folder icons). The shared gallery is available from Bookmark Properties and each macro's menu settings. It supports name search, ascending/descending name order, file/folder categories, and standard/light/open-folder/clone variants. Variant counts are 857 standard, 52 light, 270 open-folder, and 72 clones. Classification is based on the distributed filenames; these filters do not remove any assets from the All view.

- Upstream: [Material Extensions / Material Icon Theme](https://github.com/material-extensions/vscode-material-icon-theme).
- Package: [material-icon-theme 5.39.0](https://registry.npmjs.org/material-icon-theme/-/material-icon-theme-5.39.0.tgz).
- License: MIT, copyright Material Extensions; the complete upstream notice is included in [Material-Icon-Theme-MIT.txt](../licenses/Material-Icon-Theme-MIT.txt).
- Provenance and original npm SHA-512 integrity value: [catalog.json](../resources/material-icon-theme/catalog.json).

The SVG bytes are preserved from the verified npm archive. `catalog.json` supplies stable IDs, display names, categories, variants, and relative SVG paths. Clone suffixes remain part of stable IDs but are omitted from display names. pbFiler validates catalog paths and IDs and resolves selections only against this versioned catalog.

Selections persist as references such as `material:python` or `material:folder-src`. They remain usable when the portable application is moved and when bookmarks are exported/imported on another PC with the same assets installed. External image and ICO selections still use file paths and should be copied separately when transferring settings. Transparency is retained in both sources.

Artwork is excluded from the source tree and CPack ZIP. Open **Tools → Settings → Icon libraries** and explicitly download Material Icon Theme. The OS-provided curl downloads the pinned official npm archive; SHA-512 is checked before tar extracts only its artwork. Installation uses a temporary directory, validates all 1,251 files, and switches to the complete library only after success. You can cancel; failures allow retry and preserve an existing installation. Downloads are stored in the per-user data directory under `icon-libraries/material-icon-theme/5.39.0/`. Existing portable `resources/material-icon-theme/icons/` installations remain usable. Saved references remain intact when artwork is absent, and become usable after downloading. The gallery works offline after installation, with lazy SVG loading and virtualized rows. No Node.js, npm installation, or VS Code installation is required.

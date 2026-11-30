# OpenMoji icons

pbFiler optionally downloads **OpenMoji 17.0.0**, the stable upstream release: **4,495 emoji designs in both color and black**, for **8,990 SVG icons**. Bookmark Properties and macro menu settings share the **Icon libraries** dialog. Choose OpenMoji in the collection selector, then browse all twelve upstream groups, choose color/black, search names, tags, emoji characters or Unicode codes, and sort names ascending or descending. Existing Material Icon Theme selections and external image/ICO files remain available.

Selections use stable references such as `openmoji:color-1F600` and `openmoji:black-1F600`. They survive settings reload, portable-folder moves, and pbFiler bookmark export/import without external image paths. Original SVG transparency is preserved. Artwork is excluded from the source tree and release ZIP. Download OpenMoji explicitly in **Tools → Settings → Icon libraries**. The pinned official npm archive is SHA-512 verified before extracting only artwork, then all 8,990 files are validated and installed in the per-user data directory under `icon-libraries/openmoji/17.0.0/`. Status, cancellation, and retry after failure are available; a previous installation is preserved until success. Existing portable `resources/openmoji/icons/` installations also remain usable. Missing artwork uses default icons while preserving saved references. Installed libraries work offline; no Node.js or npm installation is needed. Building the app does not download artwork.

## Attribution and license

Emoji artwork by **OpenMoji**, the open-source emoji and icon project: **Benedikt Groß, Daniel Utz, HfG Schwäbisch Gmünd and the OpenMoji contributors**. Artwork is licensed under **[CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/)**. Attribution is also visible in **Help → About pbFiler**, with links to OpenMoji and the license.

- [Official project](https://openmoji.org/) and [stable release 17.0.0](https://github.com/hfg-gmuend/openmoji/releases/tag/17.0.0).
- [Complete upstream license](../licenses/OpenMoji-CC-BY-SA-4.0.txt).
- [Attribution notice](../resources/openmoji/NOTICE.txt) and [individual artwork authors](../resources/openmoji/AUTHORS.json).
- [Catalog, provenance and npm SHA-512 integrity](../resources/openmoji/catalog.json).

The official `openmoji@17.0.0` npm archive was verified against its published SHA-512 integrity before extraction. All color/black SVG bytes are unchanged. Only filenames and catalog metadata are adapted for pbFiler. The OpenMoji artwork and derived catalog metadata remain under CC BY-SA 4.0; pbFiler's application code is separately licensed under MIT. No upstream JavaScript helper code or fonts are bundled.

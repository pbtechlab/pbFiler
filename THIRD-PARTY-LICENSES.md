# Third-party licenses

pbFiler uses the following third-party software.

- OpenMoji 17.0.0 — CC BY-SA 4.0. Emoji artwork by Benedikt Groß, Daniel Utz, HfG Schwäbisch Gmünd and the OpenMoji contributors. All 4,495 color designs and 4,495 black SVGs are optionally downloaded unchanged from the official npm package; artwork is not shipped in the app or source tree. Filenames/catalog metadata are adapted; artwork and derived metadata retain CC BY-SA 4.0. See [the project](https://openmoji.org/), [license](licenses/OpenMoji-CC-BY-SA-4.0.txt), [notice](resources/openmoji/NOTICE.txt), and [provenance](docs/openmoji.md).
- Material Icon Theme 5.39.0 — MIT License, copyright Material Extensions. All 1,251 SVG assets are optionally downloaded from the official npm package for bookmark and macro icon selection; artwork is not shipped in the app or source tree. See `licenses/Material-Icon-Theme-MIT.txt` and [asset provenance](docs/material-icons.md).
- Slint 1.18.1 (Windows) / 1.18.1 (macOS) — Slint Royalty-free License 2.0. The application displays the required “Made with Slint” attribution in its About view. See `licenses/Slint-Royalty-free-2.0.md`; SDK dependency notices and license texts are preserved in `licenses/Slint-THIRDPARTY.md` for Windows and `Contents/Resources/licenses/slint-sdk/` for the macOS SDK.
- JSON for Modern C++ 3.11.3 — MIT License. See `licenses/nlohmann-json-MIT.txt`.
- PCRE2 10.47 — BSD-3-Clause WITH PCRE2-exception. RenameEngine links the bundled static 8-bit library without JIT. See `licenses/PCRE2-BSD-3-Clause.txt`.
- Lua 5.4.8 — MIT License. The bundled interpreter is linked statically and initialized only when a Lua macro is first run. See `licenses/Lua-5.4-MIT.txt`.
- QuickJS-NG 0.15.1 (`fd0a021`) — MIT License. The bundled interpreter is linked statically without its libc module and initialized only when a JavaScript macro is first run. See `licenses/QuickJS-NG-MIT.txt`.
- Python 3 — Python Software Foundation License. Python is not bundled or linked at build time; when explicitly used, pbFiler discovers and dynamically loads a compatible user-installed CPython runtime.

The complete selected license texts are distributed in the `licenses/` directory. Development checkouts also retain the upstream notices beside each dependency under `third_party/`.

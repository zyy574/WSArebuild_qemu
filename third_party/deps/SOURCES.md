# third_party/deps — dependency source archives

Pre-downloaded source archives used by the MSVC/clang-cl build (`host/scripts/deps/`).
The archives are unmodified upstream release tarballs. The full license texts are also collected under
`LICENSES/third-party/` for convenience.

| Archive | Version | Upstream | SHA-256 | License | License text |
| --- | --- | --- | --- | --- | --- |
| `glib-2.88.0.tar.xz` | 2.88.0 | https://download.gnome.org/sources/glib/2.88/glib-2.88.0.tar.xz | `3546251ccbb3744d4bc4eb48354540e1f6200846572bab68e3a2b7b2b64dfd07` | LGPL-2.1-or-later (plus other licenses for some files) | `LICENSES/third-party/glib-2.88.0/` |
| `pixman-0.46.4.tar.gz` | 0.46.4 | https://www.cairographics.org/releases/pixman-0.46.4.tar.gz | `d09c44ebc3bd5bee7021c79f922fe8fb2fb57f7320f55e97ff9914d2346a591c` | MIT | `LICENSES/third-party/pixman-0.46.4/` |
| `pixman-0.34.0.tar.gz` | 0.34.0 | https://www.cairographics.org/releases/pixman-0.34.0.tar.gz | `21b6b249b51c6800dc9553b65106e1e37d0e25df942c90531d4c3997aa20a88e` | MIT | `LICENSES/third-party/pixman-0.34.0/` |
| `libffi-3.5.2.tar.gz` | 3.5.2 | https://github.com/libffi/libffi/releases/download/v3.5.2/libffi-3.5.2.tar.gz | `f3a3082a23b37c293a4fcd1053147b371f2ff91fa7ea1b2a52e335676bac82dc` | MIT | `LICENSES/third-party/libffi-3.5.2/` |
| `pcre2-10.46.tar.gz` | 10.46 | https://github.com/PCRE2Project/pcre2/releases/download/pcre2-10.46/pcre2-10.46.tar.gz | `8d28d7f2c3b970c3a4bf3776bcbb5adfc923183ce74bc8df1ebaad8c1985bd07` | BSD-3-Clause | `LICENSES/third-party/pcre2-10.46/` |
| `zlib-1.3.1.tar.gz` | 1.3.1 | https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz | `9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23` | zlib | `LICENSES/third-party/zlib-1.3.1/` |
| `libpng-1.6.44.tar.gz` | 1.6.44 | https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.44.tar.gz | `0ef5b633d0c65f780c4fced27ff832998e71478c13b45dfb6e94f23a82f64f7c` | libpng | `LICENSES/third-party/libpng-1.6.44/` |
| `lz4-1.10.0.tar.gz` | 1.10.0 | https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz | `537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b` | BSD-2-Clause | `LICENSES/third-party/lz4-1.10.0/` |
| `libxml2-2.9.2.tar.gz` | 2.9.2 | https://github.com/GNOME/libxml2/archive/refs/tags/v2.9.2.tar.gz | `ba970d5e1bdd3b9da8971aec2dec4a1b79688b11d4a13699f26c445c647e1583` | MIT | `LICENSES/third-party/libxml2-2.9.2/` |

Notes:

- `pixman-0.34.0` is the official Android Emulator 36.1 pin used by `build_deps.ps1`; `build_pixman46.ps1`
  upgrades the sysroot to `pixman-0.46.4` (the final version linked by the mainline build).
- Not required for the headless x64 build: SDL2, protobuf, libuuid (Windows `rpcrt4` is used instead),
  SwiftShader/ANGLE/Vulkan (runtime renderer libraries come from the official emulator package or are built separately).
- Build scripts expect this directory as `DEPS_SOURCE_DIR` (the default when run from the repository).
- To verify the archives, compare `Get-FileHash -Algorithm SHA256` (PowerShell) or `sha256sum` against the table above.
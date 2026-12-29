# Third-party notices

[MITNC-1.0](LICENSE) covers the original work in Astra Native. Existing rights
in third-party material remain with the respective rights holders. These
notices apply independently of the project's license.

## Registry and collision data

The lookup tables in `vendor/native-client/src/block_table.inc` and
`vendor/native-client/src/item_table.inc` use compatibility data from
[PrismarineJS/minecraft-data](https://github.com/PrismarineJS/minecraft-data#license)
for Java 1.21.11. The generators used the data packaged with
[`minecraft-data` 3.119.0](https://www.npmjs.com/package/minecraft-data/v/3.119.0).
The upstream project identifies this data as MIT-licensed. The following
notice applies to that material.

```text
MIT License

Copyright (c) PrismarineJS minecraft-data contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

Registry identifiers, numeric bounds and defaults also reflect the Java
1.21.11 registry reports used for protocol interoperability. The reports,
game implementation, game jars and original textures are not distributed
in this repository.

## Build dependencies

The build links to libraries supplied by the user or their operating system.

- [OpenSSL](https://github.com/openssl/openssl/blob/master/LICENSE.txt) provides libcrypto.
- [zlib](https://www.zlib.net/zlib_license.html) provides compression.
- The optional Java compatibility harness uses a separately provided
  [Netty](https://github.com/netty/netty/blob/4.1/LICENSE.txt) runtime and
  server classes. CMake does not build that harness.

When distributing a binary, review the notices for the exact dependency
versions you include. Server-provided content, resource packs and skins
remain subject to their own terms.

## Project license template

The [MIT + NO CLAUDE v1.0 license](https://github.com/the-shop/mitnc/blob/v1.0/LICENSE)
is used with the copyright line set for this project. See its
[adoption instructions](https://github.com/the-shop/mitnc/tree/v1.0).

# Native core

This is the portable core from the author's Astra ESP32-P4 client, with
desktop adapters for sockets, file-backed storage and rendering. The
directory name preserves the include paths of the original integration.
The normal build uses the sources in this directory. It does not require
the board checkout, firmware, captures or ESP-IDF.

The native protocol library is built from the files listed under
`astra_protocol` in the top-level CMake file. The main entry point is
`client/main.cpp`. The C++ dialog and ladder fixtures are part of CTest.
`DialogCodec.java`, `src/status.cpp` and `src/local_acceptance.cpp` are
optional development harnesses outside the normal build.

The P4 comparison build in `cmake/p4_preview.cmake` is intended for
maintainers with a compatible local board tree. Its inputs are read-only.
The comparison was tested against the original P4 source baseline
`2ec89dc` with six extra tests and local terrain fixtures. Those fixtures
are not included here. A newer, unreviewed inventory or movement module
will stop that comparison at configure time. Use the default build for a
standalone checkout.

See [third-party notices](../../THIRD_PARTY_NOTICES.md) for data provenance.

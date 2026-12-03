# xmdMemoryPool 2.0.0 dependency

Source: https://github.com/xmd-hs/xmdMemoryPool/releases/tag/v2.0.0
Assets: Linux x86_64 GNU shared/static tarballs and Windows AMD64 MSVC shared/static ZIPs
Release assets refreshed upstream on 2026-12-03 from commit
`6b6de7598c8a7d2e932a4438394373d529005a73`.
All four SHA-256 values are recorded in `SHA256SUMS-2.0.0.txt` and match the
upstream release manifest.

The public headers, CMake package and static library are the unmodified release
contents. The refreshed package also adds the large-cache configuration API
and extra allocation/cache statistics. CMake currently selects the static
variant for Linux GNU and Windows MSVC builds; shared variants are included for
consumers that need dynamic deployment.

Select shared linkage with `-DXMD_MEMORY_POOL_SHARED=ON` in a fresh build
directory. The pool packages support Windows MSVC; the transport server core
still uses Linux epoll and is not made Windows-compatible by this dependency.
Windows packages have been checksum-verified; their consumer build has not
been run locally in this update.

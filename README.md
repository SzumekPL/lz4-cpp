<p align="center">
  <img width="559" src="docs/logo.svg" alt="lz4-cpp: very fast compression for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-0ea5e9?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/lz4-1.11.1-4ade80?style=flat-square" alt="lz4 1.11.1">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 22 lines in C, 3 with lz4-cpp">

**The LZ4 you know, without the pain of C.**

A small C++17/C++23 wrapper for [LZ4](https://github.com/lz4/lz4) 1.11.1 (liblz4), the C library that packs and unpacks data very fast, but does not pack it as small as others.

- **Easy:** one line to pack, one line to unpack.
- **Safe:** `LZ4F_*` contexts free themselves, and a size limit protects you from zip bombs.
- **Clear:** errors are values (`std::expected`), or exceptions with `lz4::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 205498 cases compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(lz4-cpp)
target_link_libraries(my_app PRIVATE lz4_cpp::lz4_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(lz4_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE lz4_cpp::lz4_cpp)
```

The install puts `lz4.h`, `lz4frame.h`, `liblz4` and the two C++17 headers in `lz4_cpp` subfolders, so it does not overwrite the files of a system lz4.

</details>

### Step 2. Use it

```cpp
#include <lz4.hpp>
#include <cstdio>
#include <string>

int main()
{
    const std::string text(10000, 'x');

    auto packed = lz4::compress(text); // an .lz4 frame, the lz4 program can read it too
    if (!packed) {
        std::fprintf(stderr, "compress: %s\n", packed.error().message.c_str());
        return 1;
    }
    auto back = lz4::decompress(*packed, 1 << 20); // at most 1 MiB of output: protects from a zip bomb
    if (!back) {
        std::fprintf(stderr, "decompress: %s\n", back.error().message.c_str());
        return 1;
    }
    const std::string same(lz4::asText(*back)); // the result as text
    std::printf("%zu -> %zu -> %zu bytes\n", text.size(), packed->size(), same.size());
}
```

In parts, when the data is not all in memory, here with exceptions (`lz4::orThrow` throws `std::system_error`):

```cpp
void compressFile(std::FILE* from, std::FILE* to)
{
    auto c = lz4::orThrow(lz4::Compressor::create(0, true)); // level 0, with a checksum of the data
    std::vector<std::uint8_t> buf(64 * 1024), out;
    for (std::size_t n; (n = std::fread(buf.data(), 1, buf.size(), from)) > 0; out.clear()) {
        lz4::orThrow(c.write(lz4::span<const std::uint8_t>(buf.data(), n), out)); // adds to out
        std::fwrite(out.data(), 1, out.size(), to);
    }
    lz4::orThrow(c.finish(out)); // the end of the frame; without it the file is cut
    std::fwrite(out.data(), 1, out.size(), to);
}

void decompressFile(std::FILE* from, std::FILE* to)
{
    auto d = lz4::orThrow(lz4::Decompressor::create());
    std::vector<std::uint8_t> buf(64 * 1024), out;
    bool whole = false;
    for (std::size_t n; (n = std::fread(buf.data(), 1, buf.size(), from)) > 0; out.clear()) {
        whole = lz4::orThrow(d.write(lz4::span<const std::uint8_t>(buf.data(), n), out));
        std::fwrite(out.data(), 1, out.size(), to);
    }
    if (!whole) // the file ended in the middle of a frame
        throw std::system_error(lz4::errc::io_read);
}
```

## 📦 Frame or block

- **A frame** (`compress`, `decompress`, `Compressor`, `Decompressor`) is the format of `.lz4` files: it has a header, knows where it ends, and can have a checksum. This is the default choice.
- **A block** (`compressBlock`, `decompressBlock`) is only the compressed data, without a header, a size and a checksum. It is for formats that save both sizes themselves (databases, game archives, protocols).

A mistake ends with an error: `decompressBlock` rejects every frame, and `decompress` does not recognize a block.

## 📖 API

| Call | What it does |
|---|---|
| `lz4::compress(src, level = 0, contentChecksum = false)` | Compresses all of `src` into one frame (`LZ4F_compressFrame`) and returns `lz4::Bytes`. |
| `lz4::decompress(src, maxSize)` | Unpacks all frames from `src`, one after another, like `lz4 -d`, and returns `lz4::Bytes`. A result longer than `maxSize` is the error `dstCapacity_tooSmall`. |
| `lz4::Compressor::create(level = 0, contentChecksum = false)` | Creates a compressor for data in parts (`LZ4F_createCompressionContext`). |
| `Compressor::write(in, out)` | Compresses all of `in` and adds the result to `out`. lz4 keeps the last incomplete block (up to 64 KB) until `flush` or `finish`. |
| `Compressor::flush(out)` | Adds everything that is left to `out`, so the other side can already unpack it. The frame goes on. |
| `Compressor::finish(out)` | Adds the rest and ends the frame. The next call starts a new frame. |
| `lz4::Decompressor::create()` | Creates a decompressor for data in parts (`LZ4F_createDecompressionContext`). |
| `Decompressor::write(in, out, maxOut = SIZE_MAX)` | Unpacks all of `in` and adds the result to `out`, also across the borders of frames. Returns `true` when the data so far ends exactly at the end of a frame. An `out` longer than `maxOut` is an error. |
| `lz4::compressBlock(src)` | Compresses `src` into one raw block (`LZ4_compress_default`). At most `LZ4_MAX_INPUT_SIZE` bytes (2 113 929 216). |
| `lz4::decompressBlock(block, maxSize)` | Unpacks one raw block (`LZ4_decompress_safe`), at most to `maxSize` bytes. |
| `lz4::Bytes` | `std::vector<std::uint8_t>` |
| `lz4::Result<T>` | `lz4::expected<T, lz4::Error>` |
| `lz4::expected`, `lz4::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `lz4::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

<details>
<summary><b>Good to know: levels, checksums, memory, streams</b></summary>
<br>

- `src`, `in`, `block` can be any `std::string`, `std::string_view`, string literal, or a `std::vector`, `std::array` or `lz4::span` of bytes, without a cast; `lz4::asText(bytes)` shows the result as text. Give a pointer or a `char` buffer with a length: `std::string_view(p, n)`. `in` must not point to data in `out`.
- `level`: 0 is the fast mode, 2–12 compress better but slower, below 0 faster but worse. Every number is correct: over 12 works like 12.
- `contentChecksum = true` adds a checksum of the data (xxHash, 4 bytes), which is checked when unpacking. By default there is none, as in the C API (the `lz4` program adds it). Without it, nobody notices some of the damage.
- `decompress` skips "skippable" frames. Anything else after the last frame is an error, as in `lz4 -d`.
- `maxSize` also limits the memory (because the vector grows, at the peak up to about 3 × `maxSize`). The size saved in the header of a frame is not used to allocate memory, lz4 only checks it at the end. Buffers of lz4 itself come on top of this, at most 8.2 MB.
- `decompressBlock` allocates `maxSize` bytes at once (but not more than 255 × the size of the block, because no more can come out of it), so give the real size if you know it.
- `Compressor` and `Decompressor` free the context themselves. You can move them, but you cannot copy them.
- After any error, `out` is the same as before the call, and the object is dead: later calls return `parameter_null`, create a new one. An object after a move and after an exception works the same way (`std::bad_alloc`; after it a part of the result of `Decompressor::write` can stay in `out`).

</details>

## 🚨 Errors

`result.error()` is `lz4::Error { std::error_code code; std::string message; }`. `code` has the value of the `LZ4F_ERROR_*` code from C and the category `lz4::category()` with the name `"lz4"`. Compare it with `lz4::errc`, which has the same names as C without the prefix: `e.code == lz4::errc::frameType_unknown`. `message` is the text from C (`LZ4F_getErrorName`), and for cut data and a dead object a sentence from the wrapper.

| `lz4::errc` | When |
|---|---|
| `dstCapacity_tooSmall` | the result is longer than `maxSize` or `maxOut`; in `decompressBlock` also some damaged blocks |
| `io_read` | `src` in `decompress` is empty or ends in the middle of a frame; also 1–6 bytes of foreign data, because lz4 recognizes a frame only after 7 bytes |
| `frameType_unknown` | this is not an lz4 frame (also something else after the last frame), from 7 bytes |
| `decompressionFailed` | a damaged block in a frame; a raw block that is damaged, cut or made with a dictionary |
| `contentChecksum_invalid`, `blockChecksum_invalid`, `headerChecksum_invalid` | the checksum does not match |
| `maxBlockSize_invalid`, `headerVersion_wrong`, `reservedFlag_set`, `frameSize_wrong` | a damaged frame |
| `srcSize_tooLarge` | `compressBlock` over `LZ4_MAX_INPUT_SIZE`, `decompressBlock` over `INT_MAX` bytes |
| `parameter_null` | an object after a move or after an earlier error |
| `allocation_failed` | lz4 did not get memory |

The other codes are in `lz4::errc` to make it complete, but this API does not return them. `LZ4F_errorCodes` and `LZ4F_getErrorCode` are in the part of `lz4frame.h` that is only for static linking (they can change with a release of lz4). They are safe here, because the version is fixed and linked statically.

## 🔍 Differences from the C API

The wrapper returns exactly the same as the C API. The test checks this mostly on bad data: in 205498 cases (64565 of them end with an error) it compares the error code with the code from C, and every byte of the result. It uses data cut in every place, every byte damaged, foreign data, many frames, "skippable" frames, garbage after a frame, a `maxSize` limit too small by one, and streams in parts of different length. The differences are there on purpose:

<details>
<summary><b>Show all 6 differences</b></summary>
<br>

1. **Many frames.** `LZ4F_decompress` stops after each frame, and `decompress` reads all of them, like `lz4 -d`. The test compares it with a loop over the frames on raw `LZ4F_decompress`.
2. **Cut data and the limit.** `LZ4F_decompress` reports neither of them, it only returns a hint bigger than 0. `decompress` returns `io_read` (`lz4file.c` from lz4 uses this code for a cut file) or `dstCapacity_tooSmall`.
3. **An object after an error or a move.** C crashes on a `NULL` context, and after an error it leaves the decompression context in an undefined state. The wrapper returns `parameter_null`.
4. **Errors of blocks.** The block API in C has no error codes, only 0 or a negative number. The wrapper changes −2 to `dstCapacity_tooSmall`, and any other negative number to `decompressionFailed`.
5. **Blocks over the limit.** In C the length of type `int` wraps around. The wrapper returns `srcSize_tooLarge`.
6. **An empty `lz4::span` with `data() == nullptr`** in `Compressor::write`. C passes it to `memcpy`, which is undefined behavior. The wrapper then gives a correct pointer.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads lz4 with FetchContent (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the static library, without the `lz4` program. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer lz4 release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: dictionaries, streaming of blocks, unpacking a part of a block (`LZ4_decompress_safe_partial`), levels and `acceleration` for blocks, the file API (`lz4file.h`), compression in many threads, and a choice of the block size in a frame (it is the default 64 KB).
- The older format `lz4 -l` (legacy) is not supported, because `lz4frame.h` does not support it: `frameType_unknown`.
- `lz4::Bytes` is a normal `std::vector`: when there is no memory for the result, it throws `std::bad_alloc`.

## 📄 License

The lz4 library (folder `lib/`) uses the BSD 2-Clause license and is linked statically here. The `lz4` program from the same repository uses the GPL, but this project does not build it. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the actual IOFile::GetSize body with real POSIX descriptors.

Mount/provider lookup and logging are substituted; fflush is counted while
calling the real libc implementation. Document and ordinary descriptors remain
authoritative; input buffers must refresh bytes written through another handle.
This checks semantics and query counts, not Android JNI or game timings.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile


def function(source, signature):
    begin = source.index(signature)
    opening = source.index("{", begin)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[begin:end]


PRELUDE = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <array>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#define __ANDROID__ 1
#define LOG_ERROR(...) ((void)0)
using u64 = std::uint64_t;
namespace fs = std::filesystem;
const fs::path document_path = "/document-tree/game/asset.bin";
unsigned provider_queries = 0, flush_calls = 0;
int CountedFlush(FILE* file) { ++flush_calls; return std::fflush(file); }
namespace Lumen::Documents {
bool IsMounted(const fs::path& path) { return path == document_path; }
}
namespace Lumen::HostFileSystem {
std::uintmax_t file_size(const fs::path& path, std::error_code& error) {
    ++provider_queries;
    if (Lumen::Documents::IsMounted(path)) {
        error = std::make_error_code(std::errc::permission_denied);
        return static_cast<std::uintmax_t>(-1);
    }
    return fs::file_size(path, error);
}
}
enum class FileAccessMode { Read, Write, ReadWrite, Append, ReadAppend, Create };
class IOFile {
public:
    FILE* file;
    fs::path file_path;
    FileAccessMode file_access_mode = FileAccessMode::Read;
    bool IsOpen() const { return file != nullptr; }
    u64 GetSize() const;
};
'''


TEST = r'''
int main(int argc, char** argv) {
    assert(argc == 2);
    const fs::path backing = fs::path(argv[1]) / "backing.bin";
    FILE* writer = std::fopen(backing.c_str(), "w+b");
    assert(writer);
    assert(std::fwrite("abcdef", 1, 6, writer) == 6);
    assert(std::fflush(writer) == 0);
    FILE* reader = std::fopen(backing.c_str(), "rb");
    assert(reader);
    IOFile document{reader, document_path};
    assert(std::fgetc(reader) == 'a');
    assert(document.GetSize() == 6);
    assert(provider_queries == 0);
    assert(flush_calls == 1);
    assert(std::ftell(reader) == 1);
    assert(std::fgetc(reader) == 'b');

    // The open descriptor remains authoritative after removal of its name.
    assert(::unlink(backing.c_str()) == 0);
    assert(::ftruncate(::fileno(writer), 3) == 0);
    assert(document.GetSize() == 3);
    assert(provider_queries == 0);
    assert(std::ftell(reader) == 2);

    // No cached length or 32-bit truncation; this is a sparse file, not payload.
    const u64 large_size = (u64{1} << 32) + 17;
    assert(::ftruncate(::fileno(writer), static_cast<off_t>(large_size)) == 0);
    assert(document.GetSize() == large_size);
    assert(provider_queries == 0);
    assert(std::ftell(reader) == 2);

    // A descriptor that is no longer a regular file must fail without fallback.
    int pipes[2];
    assert(::pipe(pipes) == 0);
    assert(::dup2(pipes[0], ::fileno(reader)) >= 0);
    assert(document.GetSize() == 0);
    assert(provider_queries == 0);
    assert(::close(pipes[0]) == 0);
    assert(::close(pipes[1]) == 0);
    assert(::close(::fileno(reader)) == 0);
    assert(document.GetSize() == 0);
    assert(provider_queries == 0);
    std::fclose(reader); // Releases FILE state; its descriptor was closed above.
    assert(std::fclose(writer) == 0);

    // Ordinary files have the same descriptor semantics, including replacement
    // of the original name, and writable streams still flush pending bytes.
    const fs::path ordinary_path = fs::path(argv[1]) / "ordinary.bin";
    FILE* ordinary_file = std::fopen(ordinary_path.c_str(), "w+b");
    assert(ordinary_file);
    IOFile ordinary{ordinary_file, ordinary_path, FileAccessMode::ReadWrite};
    assert(std::fwrite("normal", 1, 6, ordinary_file) == 6);
    assert(ordinary.GetSize() == 6);
    const auto renamed = fs::path(argv[1]) / "renamed.bin";
    assert(::rename(ordinary_path.c_str(), renamed.c_str()) == 0);
    FILE* replacement = std::fopen(ordinary_path.c_str(), "wb");
    assert(replacement);
    assert(std::fwrite("x", 1, 1, replacement) == 1);
    assert(std::fclose(replacement) == 0);
    assert(ordinary.GetSize() == 6);
    assert(::unlink(renamed.c_str()) == 0);
    assert(ordinary.GetSize() == 6);
    assert(std::fseek(ordinary_file, 100, SEEK_SET) == 0);
    assert(ordinary.GetSize() == 6 && std::ftell(ordinary_file) == 100);
    assert(std::fgetc(ordinary_file) == EOF);
    assert(std::fclose(ordinary_file) == 0);
    IOFile closed{nullptr, document_path};
    assert(closed.GetSize() == 0);
    assert(provider_queries == 0);

    // Every writable mode, including ReadWrite and ReadAppend, publishes
    // buffered output before the descriptor size query.
    for (const auto mode : {FileAccessMode::Write, FileAccessMode::ReadWrite,
                           FileAccessMode::Append, FileAccessMode::ReadAppend,
                           FileAccessMode::Create}) {
        FILE* stream = std::tmpfile();
        assert(stream);
        char output_buffer[4096];
        assert(std::setvbuf(stream, output_buffer, _IOFBF, sizeof(output_buffer)) == 0);
        IOFile writable{stream, ordinary_path, mode};
        assert(std::fwrite("pending", 1, 7, stream) == 7);
        const auto prior_flushes = flush_calls;
        assert(writable.GetSize() == 7);
        assert(flush_calls == prior_flushes + 1);
        assert(std::ftell(stream) == 7);
        assert(std::fclose(stream) == 0);
    }

    FILE* small_writer = std::fopen(ordinary_path.c_str(), "wb");
    assert(small_writer);
    for (unsigned i = 0; i < 8192; ++i) assert(std::fputc(i % 251, small_writer) != EOF);
    assert(std::fclose(small_writer) == 0);
    FILE* small_reader = std::fopen(ordinary_path.c_str(), "rb");
    assert(small_reader);
    char input_buffer[4096];
    assert(std::setvbuf(small_reader, input_buffer, _IOFBF, sizeof(input_buffer)) == 0);
    IOFile small{small_reader, ordinary_path};
    const auto prior_flushes = flush_calls;
    off_t previous_read_end = 0;
    unsigned read_ahead_advances = 0;
    for (unsigned i = 0; i < 8192; ++i) {
        assert(small.GetSize() == 8192);
        assert(std::fgetc(small_reader) == static_cast<int>(i % 251));
        const auto read_end = ::lseek(::fileno(small_reader), 0, SEEK_CUR);
        if (read_end != previous_read_end) ++read_ahead_advances;
        previous_read_end = read_end;
    }
    assert(read_ahead_advances > 0);
    assert(flush_calls == prior_flushes + 8192 && provider_queries == 0);
    assert(std::fclose(small_reader) == 0);
    FILE* coherent_writer = std::fopen(ordinary_path.c_str(), "w+b");
    assert(coherent_writer);
    assert(std::fwrite("abcdef", 1, 6, coherent_writer) == 6);
    assert(std::fflush(coherent_writer) == 0);
    FILE* coherent_reader = std::fopen(ordinary_path.c_str(), "rb");
    assert(coherent_reader);
    IOFile coherent{coherent_reader, ordinary_path};
    assert(std::fgetc(coherent_reader) == 'a');
    assert(std::fseek(coherent_writer, 1, SEEK_SET) == 0);
    assert(std::fwrite("Z", 1, 1, coherent_writer) == 1);
    assert(std::fflush(coherent_writer) == 0);
    assert(coherent.GetSize() == 6);
    assert(std::fgetc(coherent_reader) == 'Z');
    assert(std::fclose(coherent_reader) == 0);
    assert(std::fclose(coherent_writer) == 0);
    std::printf("PASS: descriptor size, rename/unlink, all writable modes, readonly_cross_handle_freshness=1 "
                "provider_queries=0 small_reads=8192 read_ahead_advances=%u\n", read_ahead_advances);
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path,
                        default=Path(__file__).resolve().parents[1] / "src/common/io_file.cpp")
    parser.add_argument("--cxx", default="c++")
    args = parser.parse_args()
    body = function(args.source.read_text(), "u64 IOFile::GetSize() const")
    body = body.replace("std::fflush(file)", "CountedFlush(file)")
    with tempfile.TemporaryDirectory(prefix="gen4-document-size-") as directory:
        directory = Path(directory)
        source = directory / "test.cpp"
        source.write_text(PRELUDE + "\n" + body + "\n" + TEST)
        binary = directory / "test"
        subprocess.run([args.cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary), str(directory)], check=True)


if __name__ == "__main__":
    main()

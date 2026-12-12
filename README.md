# Zypr 

A ZIP extractor built from scratch in C. No external libraries. Just raw bytes.

Implements the ZIP format spec and a full DEFLATE decompressor (RFC 1951) by hand — bit reader, Huffman trees, LZ77 back-references, all of it.

## Features

- List and extract ZIP files from the command line
- Supports compression method 0 (stored) and method 8 (DEFLATE)
- Full inflate implementation: stored, fixed Huffman and dynamic Huffman blocks
- Checks the CRC-32 of every file it extracts
- Creates folders, and refuses unsafe paths such as `../../file` ("zip slip")
- Zero dependencies — just a C compiler

Not supported: encrypted entries, ZIP64 (archives over 4 GB or 65535 entries), split archives, and other compression methods such as bzip2.

## Installation

### Homebrew
```bash
brew tap sarthak0116/zypr
brew trust --formula sarthak0116/zypr/zypr   # newer Homebrew asks you to trust third-party formulae
brew install zypr
```

### Build from source
```bash
git clone https://github.com/sarthak0116/ZYPR
cd ZYPR
make
```

## Usage

```bash
# Extract a ZIP file into the current directory
zypr archive.zip

# List contents without extracting
zypr -l archive.zip

# Extract to a specific directory
zypr -o output_dir archive.zip
```

## Tests

```bash
make test
```

The tests (Python 3 standard library only) build ZIP files with Python's `zipfile`, `zlib` and Info-ZIP's `zip`, extract them with zypr, and compare every byte. They cover every block type, folders, empty files, data descriptors, archive comments, corrupt and truncated input, and zip-slip paths.

## Project Structure

```
ZYPR/
├── src/
│   ├── main.c        — command line: listing, extracting, folders, safe paths
│   ├── zip.c         — ZIP format parsing, CRC-32
│   └── inflate.c     — DEFLATE decompressor
├── include/
│   ├── zip.h
│   └── inflate.h
├── tests/
│   └── run_tests.py  — end-to-end tests
├── demo/
│   └── wq.zip
└── makefile
```

## How it works

ZIP files have three main sections:

1. **Local file headers + data** — one per file, scattered through the archive
2. **Central directory** — an index of all files, sitting near the end
3. **End of Central Directory (EOCD)** — the very last thing in the file, points to the central directory

Zypr scans backwards from the end of the file to find the EOCD, then walks the central directory to find each file, then decompresses them using a hand-written DEFLATE implementation.

## What is DEFLATE?

DEFLATE (used by most ZIP files) combines two algorithms:

- **LZ77** — replaces repeated byte sequences with back-references ("go back 20 bytes, copy 5 bytes")
- **Huffman coding** — encodes symbols with variable-length bit codes, shorter for common symbols

Zypr implements the full inflate algorithm including stored blocks, fixed Huffman blocks, and dynamic Huffman blocks.

"""Derive a browser-only boot_archive from the locked January 1 Rust image."""
import gzip
import hashlib
import io
import sys
import tarfile
import zlib
from pathlib import Path

# Only this exact UFS layout is supported. /usr.lgz segment 598 occupies
# consecutive blocks of the outer UFS. All ten blocks of bin/sysinfo are
# consecutive inside it. Do not apply these offsets to a different build.
BASE = "59680bf107b26ab06c06f17309b59a6b2a31057d08399fecb547e98316536fdf"
SCRIPT = "b18210bcd4dd88cddbfed70df8ec715f5a8fc3947015e910121c835b595c2c57"
SEGMENT = slice(335636547, 335636547 + 46396)
SYSINFO = slice(12288, 12288 + 38417)


def customize(script):
    if hashlib.sha256(script).hexdigest() != SCRIPT:
        raise ValueError("Unexpected sysinfo revision")
    # Keep the PI's option parsing, cache checks, JSON and -p serializers,
    # cache writes and output. Replace only the platform discovery code.
    probes = Path(__file__).with_name("sysinfo-browser.sh").read_bytes()
    start = script.index(b"# configfile here")
    formatter = script.index(b"# Sets REPLY to $1 as it is written")
    uuid = script.index(b"function valid_uuid()")
    emit = script.index(b"PARSABLE_OUTPUT=$(output_parsable)")
    result = script[:start] + script[formatter:uuid] + probes + b"\n" + script[emit:]
    if len(result) > len(script):
        raise ValueError("Script exceeds its original allocation")
    return result.ljust(len(script), b"\n")


def build(source, destination):
    image = bytearray(source.read_bytes())
    if hashlib.sha256(image).hexdigest() != BASE:
        raise ValueError("Expected the locked January 1 Rust browser archive")
    packed = image[SEGMENT]
    block = bytearray(zlib.decompress(packed[1:]))
    block[SYSINFO] = customize(bytes(block[SYSINFO]))
    # Preserve the lofi index and both UFS allocation maps. The decoder
    # stops at the zlib end marker before the zero padding.
    replacement = packed[:1] + zlib.compress(block, 9)
    if len(replacement) > len(packed):
        raise ValueError("Compressed segment exceeds its original allocation")
    image[SEGMENT] = replacement.ljust(len(packed), b"\0")
    if zlib.decompress(image[SEGMENT][1:]) != block:
        raise ValueError("Compressed segment failed verification")
    # The streaming downloader expects the PI layout with the data
    # immediately after the first 512-byte header.
    info = tarfile.TarInfo("platform-20261227T152814Z/i86pc/amd64/boot_archive")
    info.size = len(image)
    with destination.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0,
                           compresslevel=6) as packed:
            with tarfile.open(fileobj=packed, mode="w|", format=tarfile.USTAR_FORMAT) as tar:
                tar.addfile(info, io.BytesIO(image))
    print(hashlib.sha256(image).hexdigest(), info.name)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: browser-image.py INPUT_UFS OUTPUT_TGZ")
    build(Path(sys.argv[1]), Path(sys.argv[2]))

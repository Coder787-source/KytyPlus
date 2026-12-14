"""Generate local hybrid LDS experiments from a user's own uncompressed cache."""
import argparse
import mmap
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

TARGETS = {0x173677e49330bd65, 0x7db3d8515f263f0f}

def extract(cache, output):
    def sized(b, p, scale=1):
        if p + 4 > len(b):
            raise ValueError("Truncated field")
        n = struct.unpack_from("<I", b, p)[0] * scale
        p += 4
        if p + n > len(b):
            raise ValueError("Truncated data")
        return b[p:p+n], p+n
    with cache.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        if len(m) < 32 or m[:8] != b"KYPROGC1":
            raise ValueError("Unknown cache format")
        version, reserved, identity_size = struct.unpack_from("<IIQ", m, 8)
        if version != 1 or reserved != 0 or identity_size > len(m)-32:
            raise ValueError("Invalid cache header")
        pos = 32 + identity_size
        sources = {}
        permutations = []
        while pos < len(m):
            if len(m)-pos < 24:
                raise ValueError("Truncated record header")
            magic, kind, size, _ = struct.unpack_from("<IIQQ", m, pos)
            if magic != 0x4352504b or size < 20 or size > len(m)-pos-24:
                raise ValueError("Invalid cache record")
            start, end = pos+24, pos+24+size
            digest = m[start:start+16]
            if kind in (1,4):
                nkey = struct.unpack_from("<I",m,start+16)[0]
                if nkey < 16 or nkey > end-start-20:
                    raise ValueError("Invalid source key")
                layout, stage, h = struct.unpack_from("<IIQ",m,start+20)
                if layout != 1:
                    raise ValueError("Unknown source key")
                if digest in sources and sources[digest] != h:
                    raise ValueError("Ambiguous source digest")
                sources[digest] = h
            elif kind in (2,3):
                permutations.append((digest,kind,start,end))
            else:
                raise ValueError("Unknown record type")
            pos = end
        for digest,kind,start,end in permutations:
            h = sources.get(digest)
            if h not in TARGETS:
                continue
            if kind != 2:
                raise ValueError("Use a cache recorded with KYTY_PROGRAM_CACHE_COMPRESS=0")
            b=m[start:end]
            _,p=sized(b,20)
            _,p=sized(b,p)
            spv,p=sized(b,p,4)
            _,p=sized(b,p,4)
            if p != len(b) or len(spv) < 20 or spv[:4] != b"\x03\x02\x23\x07":
                raise ValueError("Invalid SPIR-V record")
            (output/f"{h:016x}-{start}-main.spv").write_bytes(spv)

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("cache",type=Path)
    ap.add_argument("sdk_bin",type=Path,help="Directory containing spirv-dis, spirv-as and spirv-val")
    ap.add_argument("output",type=Path)
    args=ap.parse_args()
    output=args.output.resolve()
    if output.exists() and any(output.iterdir()):
        ap.error("Output directory must be empty")
    with tempfile.TemporaryDirectory() as temp:
        work=Path(temp)
        extract(args.cache,work)
        subprocess.run([sys.executable,str(Path(__file__).with_name("build-hybrid-lds.py")),
                        str(work),str(args.sdk_bin.resolve()),str(output)],check=True)
    print("Local experimental modules created. Set KYTY_HYBRID_LDS_DIR to",output)

if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Generate the opt-in Astro Bot timing plan from a pinned community patch.

The community JSON is downloaded on demand, not redistributed in KytyPlus.
Only the timer, manual toggle, and related physics/stability edits are selected.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import urllib.request


SOURCE = ("https://raw.githubusercontent.com/KytyPS5/KytyPS5-Modules/"
          "4a3dbb85a7c08bf70210f487b2ace9edc7da638c/patches/json/"
          "PPSA21567_01_019_000_Astro_Bot_1.json")
SOURCE_SHA256 = "f44b7dd37e5b220a8d116eafd2dd97fd26353e1613b5cea8598fd89001ce6bfb"
PLAN_SHA256 = "0617d2dbc207e27f2844929c4ed26fa2ff7739c0058bfefc661b90b57362aa1d"
TITLE, VERSION, PROCESS = "PPSA21567", "01.019.000", "eboot.bin"


def generate(source):
    if hashlib.sha256(source).hexdigest() != SOURCE_SHA256:
        raise ValueError("Community patch checksum mismatch")
    doc = json.loads(source)
    if (doc["id"], doc["version"], doc["process"]) != (TITLE, VERSION, PROCESS):
        raise ValueError("Unexpected title, version or executable")
    doc["mods"] = [doc["mods"][i] for i in (2, 4, 15)]
    for mod in doc["mods"]:
        mod["enabled"] = True
    generated = add_bonus(add_adaptive_gate(doc))
    generated["name"] = "Astro Bot 01.019.000: stock timing at 30 FPS or above, delta time +1.5% below"
    result = json.dumps(generated, indent=2).encode("utf-8")
    if hashlib.sha256(result).hexdigest() != PLAN_SHA256:
        raise ValueError("Generated plan does not match the gameplay-tested preset")
    return result


def add_adaptive_gate(doc):
    mem=[w for m in doc["mods"] for w in m["memory"]]
    CAVE, LIMIT, AUTO=0x12002d80,0x12002e18,0x12002e20
    MANUAL, PREV=0x12000e80,0x12000e20
    code=bytearray()
    def emit(x): code.extend(bytes.fromhex(x))
    def addr(): return CAVE+len(code)
    def rip(x, size=0): code.extend(struct.pack("<i",x-(addr()+4+size)))
    def jmp(target):
        emit("e9"); rip(target)
    def at(target):
        assert addr()<=target
        code.extend(b"\xcc"*(target-addr()))
    def put(address, before, after):
        before=bytes.fromhex(before)
        assert len(before)==len(after)
        candidates=[w for w in mem if int(w["offset"],16)<=address and address+len(before)<=int(w["offset"],16)+len(w["on"])//2]
        assert len(candidates)==1,(hex(address),len(candidates))
        w=candidates[0]
        data=bytearray.fromhex(w["on"])
        local=address-int(w["offset"],16)
        assert data[local:local+len(before)]==before,(hex(address),data[local:local+len(before)].hex())
        data[local:local+len(before)]=after
        w["on"]=data.hex()
    def jump_from(here,dest,n):
        return b"\xe9"+struct.pack("<i",dest-(here+5))+b"\x90"*(n-5)
    sample=addr()
    emit("c5f92e05"); rip(LIMIT) # ucomisd xmm0, [1/30]
    emit("0f9605"); rip(AUTO) # setbe byte [stock if >=30 FPS]
    emit("c5fb102d"); rip(PREV) # preserve the prior-sample load we displaced
    jmp(0x12000b6b)
    put(0x12000b63,"c5fb102db5020000",jump_from(0x12000b63,sample,8))
    gates=[
        (0x12000d27,"803d5201000000"),
        (0x12000d40,"803d3901000000"),
        (0x12003316,"803d63dbffff00"),
        (0x12004074,"803d05ceffff00"),
        (0x12006018,"803d61aeffff00"),
    ]
    for here,old in gates:
        start=addr()
        emit("803d"); rip(MANUAL,1); emit("00")
        emit("7507") # manual off: keep NZ and skip second cmp
        emit("803d"); rip(AUTO,1); emit("00") # otherwise ZF means dt active
        jmp(here+7) # keep the compare flags for the original conditional branch
        put(here,old,jump_from(here,start,7))
    # Main update always samples while manually enabled; with the adaptive gate off,
    # use the stock double-time accessor rather than returning the sampled delta.
    put(0x1200331d,"7527",bytes.fromhex("751d"))
    at(LIMIT)
    code.extend(struct.pack("<d",1.0/30.0))
    assert addr()==AUTO
    code.append(1) # stock until a valid interval has been measured
    for w in mem:
        lo=int(w["offset"],16)
        assert not (CAVE<lo+len(w["on"])//2 and lo<CAVE+len(code)),hex(lo)
    doc["mods"][0]["memory"].append(dict(offset=hex(CAVE),on=code.hex(),off="00"*len(code)))
    # Preserve the balanced 1/24-second original cap, tuned up by 3%.
    put(0x12002d20, struct.pack("<d", 1.0 / 20.0).hex(),
        struct.pack("<d", (1.0 / 24.0) * 1.03))
    return doc


def add_bonus(doc):
    # Scale the reported delta after the unscaled smoothing state has been stored.
    cave, auto, manual, multiplier=0x12002e28,0x12002e20,0x12000e80,0x12002e68
    here, resume, float_dt=0x12000c4c,0x12000c58,0x12000e08
    code=bytearray()
    def emit(h):code.extend(bytes.fromhex(h))
    def rip(addr,tail=0):code.extend(struct.pack("<i",addr-(cave+len(code)+4+tail)))
    def cmpzero(addr):
        emit("803d"); rip(addr,1); emit("00")
    def branch(op):
        emit(op); index=len(code); code.append(0); return index
    cmpzero(manual)
    manual_off=branch("75")
    cmpzero(auto)
    at_or_above=branch("75")
    emit("c5eb5915"); rip(multiplier) # vmulsd xmm2,xmm2,[1.015]
    for branch_offset in (manual_off,at_or_above):
        code[branch_offset]=len(code)-(branch_offset+1)
    emit("c5eb5aca") # vcvtsd2ss xmm1,xmm2,xmm2
    emit("c5fa110d"); rip(float_dt) # store the same float output as the original
    emit("e9"); rip(resume)
    code.extend(b"\xcc"*(multiplier-cave-len(code)))
    assert cave+len(code)==multiplier
    code.extend(struct.pack("<d",1.015))
    all_writes=[w for m in doc["mods"] for w in m["memory"]]
    for w in all_writes:
        lo=int(w["offset"],16)
        assert not (cave<lo+len(w["on"])//2 and lo<cave+len(code)),hex(lo)
    core=next(w for w in doc["mods"][0]["memory"] if w["offset"]=="0x12000a00")
    data=bytearray.fromhex(core["on"])
    i=here-int(core["offset"],16)
    assert data[i:i+12]==bytes.fromhex("c5eb5acac5fa110db0010000")
    data[i:i+12]=b"\xe9"+struct.pack("<i",cave-(here+5))+b"\x90"*7
    core["on"]=data.hex()
    doc["mods"][0]["memory"].append(dict(offset=hex(cave),on=code.hex(),off="00"*len(code)))
    return doc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, help="Use a local copy of the pinned community JSON")
    paths = parser.add_mutually_exclusive_group()
    paths.add_argument("--output", type=Path,
                       help="Write to this file (default: AstroBot-Adaptive-Timing.json)")
    paths.add_argument("--install", type=Path, metavar="LAUNCHER_DIR",
                       help="Install for the KytyPlus launcher in this folder")
    args = parser.parse_args()
    try:
        destination = args.output or Path("AstroBot-Adaptive-Timing.json")
        if args.install:
            if not any((args.install / name).is_file()
                       for name in ("kyty_launcher.exe", "kyty_launcher", "KytyPlus")):
                raise ValueError("--install must point to the folder containing the launcher")
            destination = args.install / "_Patches" / (TITLE + ".json")
        if destination.exists():
            raise FileExistsError(f"{destination} already exists; back it up before replacing it")
        if args.source:
            source = args.source.read_bytes()
        else:
            with urllib.request.urlopen(SOURCE, timeout=30) as response:
                source = response.read(1024 * 1024 + 1)
        result = generate(source)
        if args.install:
            destination.parent.mkdir(exist_ok=True)
        with destination.open("xb") as stream:
            stream.write(result)
        print(f"Wrote {destination}")
    except (OSError, ValueError) as exc:
        parser.exit(1, f"Astro Bot timing preset: {exc}\n")


if __name__ == "__main__":
    main()


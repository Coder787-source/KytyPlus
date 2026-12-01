#!/usr/bin/env python3
"""Rank observed binding identities; no automatic semantic labels or fake profile."""
import argparse, collections, json, pathlib, struct, sys

def read_frames(path):
    frames=[]
    for n,line in enumerate(path.open(encoding='utf-8'),1):
        try: d=json.loads(line)
        except json.JSONDecodeError as e: raise ValueError(f'line {n}: {e}') from e
        if 'profile_error' in d:
            print('Profile error:', d['profile_error'], file=sys.stderr); continue
        if d.get('title_id')!='PPSA01341': raise ValueError(f'line {n}: not PPSA01341')
        frames.append(d)
    if not frames: raise ValueError('No frame records')
    if len({f['app_ver'] for f in frames})!=1: raise ValueError('Mixed game versions')
    if len({f['frame'] for f in frames})!=len(frames): raise ValueError('Duplicate frame numbers')
    return frames

def summarize(frames):
    images=collections.Counter(); buffers=collections.Counter(); snapshots={}
    good=[f for f in frames if not f['overflow']]
    for f in good:
        for v in f['images']:
            if not v['ambiguous'] and v['address'] and v['bytes']:
                images[(v['shader'],v['resource'],v['format'],v['width'],v['height'])]+=1
        for v in f['buffers']:
            if v['address'] and v['bytes']:
                key=v['shader'],v['resource'];buffers[key]+=1
                if 'words' in v: snapshots.setdefault(key,[]).append((f['frame'],v['words']))
    return good,images,buffers,snapshots

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('trace',type=pathlib.Path);p.add_argument('--top',type=int,default=20);p.add_argument('--shader',type=lambda x:int(x,0));a=p.parse_args()
    frames=read_frames(a.trace);good,images,buffers,snapshots=summarize(frames)
    print(f"PPSA01341 {frames[0]['app_ver']}: {len(good)}/{len(frames)} non-overflow frames")
    formats={1:'RGBA8',2:'R32F',3:'D32F',4:'RG16F',5:'RG32F',7:'R8'}
    for label,accepted in [('Color-shaped', {1}),('Depth-shaped',{2,3}),('Velocity-shaped',{4,5}),('Mask-shaped',{7})]:
        print(f'\n{label} candidates (format alone does not establish purpose):')
        for (shader,resource,fmt,w,h),count in [(k,v) for k,v in images.most_common() if k[2] in accepted and (a.shader is None or k[0]==a.shader)][:max(a.top,0)]:
            print(f'  shader=0x{shader:016x} resource={resource:3d} {formats.get(fmt,fmt)} {w}x{h} frames={count}')
    print('\nBuffer bindings:')
    for (shader,resource),count in [(k,v) for k,v in buffers.most_common() if a.shader is None or k[0]==a.shader][:max(a.top,0)]:
        print(f'  shader=0x{shader:016x} resource={resource:3d} frames={count} snapshots={len(snapshots.get((shader,resource),[]))}')
    if a.shader is not None:
        for (shader,resource),data in snapshots.items():
            if shader!=a.shader: continue
            print(f'\nScalar snapshot shader=0x{shader:016x} resource={resource}:')
            for i in range(min((len(words) for _,words in data),default=0)):
                values=[struct.unpack('<f',struct.pack('<I',words[i]))[0] for _,words in data]
                print(f'  offset={i*4:3d} first={values[0]:.7g} last={values[-1]:.7g} different={len(set(words[i] for _,words in data))}')
    print('\nNo semantic mappings are automatically verified. Inspect the shader instructions and actual scene data before creating a profile.')

if __name__=='__main__':
    try: main()
    except (OSError,ValueError,KeyError,TypeError) as e: sys.exit(str(e))

"""Local, exact-module hybrid LDS experiment. No guest shader data is committed."""
import collections
import hashlib
import json
import pathlib
import os
import re
import subprocess
import sys

root=pathlib.Path(sys.argv[1])
sdk=pathlib.Path(sys.argv[2])
out=pathlib.Path(sys.argv[3])
out.mkdir(parents=True,exist_ok=True)
def tool(name):
    return str(sdk / (name + ('.exe' if os.name == 'nt' else '')))
targets={'173677e49330bd65','7db3d8515f263f0f'}
report=[]
for f in sorted(root.glob('*-main.spv')):
    if f.name.split('-')[0] not in targets:
        continue
    dis=subprocess.check_output([tool('spirv-dis'),str(f)],text=True)
    if not re.search(r'%lds_dwords = OpVariable \S+ StorageBuffer',dis):
        continue
    # Require exactly the observed simple 32-bit storage-backed shader form.
    if 'OpMemoryModel Logical GLSL450' not in dis or 'LocalSize 64 1 1' not in dis:
        raise ValueError('unrecognized memory/workgroup mode')
    if 'OpAtomic' in dis or 'OpControlBarrier' in dis or re.search(r'OpVariable \S+ Workgroup',dis):
        raise ValueError('unsupported atomic, barrier, or existing shared storage')
    if 'OpName %lds_dwords "lds_dwords"' not in dis:
        raise ValueError('LDS not identified')
    lines=dis.splitlines()
    ids=collections.Counter(re.findall(r'%[A-Za-z0-9_]+',dis))
    defs={}
    for line in lines:
        m=re.match(r'\s*(%\w+) = (.*)',line)
        if m: defs[m[1]]=m[2]
    bases=[i for i,v in defs.items() if re.fullmatch(r'OpSelect %uint %\w+ %\w+ %uint_0',v)
           and re.fullmatch(r'OpIMul %uint %\w+ %uint_12288',defs.get(v.split()[3],''))]
    if len(bases)!=1:raise ValueError(f'ambiguous workgroup base {bases}')
    base=bases[0]
    result=[]; nread=nwrite=0; i=0
    while i<len(lines):
        line=lines[i]
        m=re.fullmatch(r'\s*(%\w+) = OpAccessChain %_ptr_StorageBuffer_uint %lds_dwords %uint_0 (%\w+)',line)
        if m:
            ptr,absolute=m.groups()
            if ids[ptr]!=2:raise ValueError('LDS pointer escapes immediate use')
            a=re.fullmatch(r'OpIAdd %uint (%\w+) (%\w+)',defs.get(absolute,''))
            if not a or base not in a.groups():raise ValueError('not proven region-relative')
            relative=a[2] if a[1]==base else a[1]
            nxt=lines[i+1]
            load=re.fullmatch(r'\s*(%\w+) = OpLoad %uint '+re.escape(ptr)+r' None',nxt)
            store=re.fullmatch(r'\s*OpStore '+re.escape(ptr)+r' (%\w+) None',nxt)
            if load:
                result.append(f'{load[1]} = OpFunctionCall %uint %hyb_read {relative} {absolute}')
                nread+=1
            elif store:
                result.append(f'%hyb_call_{nwrite} = OpFunctionCall %void %hyb_write {relative} {absolute} {store[1]}')
                nwrite+=1
            else: raise ValueError('unsupported LDS pointer operation')
            i+=2;continue
        if re.match(r'\s*OpMemoryBarrier ',line):
            if line.strip()!='OpMemoryBarrier %uint_3 %uint_72':
                raise ValueError('unrecognized memory barrier')
            line='OpMemoryBarrier %uint_3 %hyb_semantics'
        result.append(line);i+=1
    # Reject any remaining reference outside declarations, OpArrayLength and names.
    for line in result:
        if '%lds_dwords' in line and not re.match(r'\s*(OpName |OpDecorate |%lds_dwords = OpVariable|%\w+ = OpArrayLength %uint %lds_dwords 0$)',line):
            raise ValueError(f'unhandled LDS use: {line}')
    if not nread or not nwrite:raise ValueError('no accesses rewritten')
    if sum('OpMemoryBarrier %uint_3 %hyb_semantics' in l for l in result)!=1:
        raise ValueError('unexpected barrier count')
    idx=next(i for i,line in enumerate(result) if re.search(r'= OpFunction ',line))
    declarations='''
%hyb_limit = OpConstant %uint 4096
%hyb_semantics = OpConstant %uint 328
%hyb_arr = OpTypeArray %uint %hyb_limit
%hyb_arrptr = OpTypePointer Workgroup %hyb_arr
%hyb_uintptr = OpTypePointer Workgroup %uint
%hyb_shared = OpVariable %hyb_arrptr Workgroup
%hyb_readtype = OpTypeFunction %uint %uint %uint
%hyb_writetype = OpTypeFunction %void %uint %uint %uint
'''
    functions='''
%hyb_read = OpFunction %uint Inline %hyb_readtype
%hyb_ri = OpFunctionParameter %uint
%hyb_ra = OpFunctionParameter %uint
%hyb_re = OpLabel
%hyb_rc = OpULessThan %bool %hyb_ri %hyb_limit
OpSelectionMerge %hyb_rm None
OpBranchConditional %hyb_rc %hyb_rl %hyb_rg
%hyb_rl = OpLabel
%hyb_rp = OpAccessChain %hyb_uintptr %hyb_shared %hyb_ri
%hyb_rv = OpLoad %uint %hyb_rp None
OpBranch %hyb_rm
%hyb_rg = OpLabel
%hyb_rgp = OpAccessChain %_ptr_StorageBuffer_uint %lds_dwords %uint_0 %hyb_ra
%hyb_rgv = OpLoad %uint %hyb_rgp None
OpBranch %hyb_rm
%hyb_rm = OpLabel
%hyb_rr = OpPhi %uint %hyb_rv %hyb_rl %hyb_rgv %hyb_rg
OpReturnValue %hyb_rr
OpFunctionEnd
%hyb_write = OpFunction %void Inline %hyb_writetype
%hyb_wi = OpFunctionParameter %uint
%hyb_wa = OpFunctionParameter %uint
%hyb_wv = OpFunctionParameter %uint
%hyb_we = OpLabel
%hyb_wc = OpULessThan %bool %hyb_wi %hyb_limit
OpSelectionMerge %hyb_wm None
OpBranchConditional %hyb_wc %hyb_wl %hyb_wg
%hyb_wl = OpLabel
%hyb_wp = OpAccessChain %hyb_uintptr %hyb_shared %hyb_wi
OpStore %hyb_wp %hyb_wv None
OpBranch %hyb_wm
%hyb_wg = OpLabel
%hyb_wgp = OpAccessChain %_ptr_StorageBuffer_uint %lds_dwords %uint_0 %hyb_wa
OpStore %hyb_wgp %hyb_wv None
OpBranch %hyb_wm
%hyb_wm = OpLabel
OpReturn
OpFunctionEnd
'''
    # Original SPIR-V version is 1.3; Workgroup globals are not listed in
    # entry-point interfaces until SPIR-V 1.4. Assemble for SPIR-V 1.3.
    stem=f.name.split("-")[0]
    if any(x["shader"]==stem for x in report):
        raise ValueError(f"multiple LDS permutations: {stem}")
    original=out/(stem+'.original.spv')
    hybrid=out/(stem+'.hybrid.spv')
    asm=out/(stem+'.spvasm')
    asm.write_text('\n'.join(result[:idx])+declarations+'\n'+'\n'.join(result[idx:])+functions,encoding='ascii')
    subprocess.run([tool('spirv-as'),'--target-env','spv1.3',str(asm),'-o',str(hybrid)],check=True)
    subprocess.run([tool('spirv-val'),'--target-env','vulkan1.3','--uniform-buffer-standard-layout',str(hybrid)],check=True)
    original.write_bytes(f.read_bytes())
    report.append(dict(shader=stem,read_sites=nread,write_sites=nwrite,shared_bytes=16384,
                       original_sha256=hashlib.sha256(original.read_bytes()).hexdigest(),
                       hybrid_sha256=hashlib.sha256(hybrid.read_bytes()).hexdigest()))
if len(report)!=2:raise ValueError(f'expected two storage-backed modules, got {len(report)}')
(out/'report.json').write_text(json.dumps(report,indent=2))
print(json.dumps(report,indent=2))

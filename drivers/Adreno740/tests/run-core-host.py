#!/usr/bin/env python3
"""Run core regressions with ASan/UBSan; poisoned-device fixtures retain quarantined memory."""
from pathlib import Path
import subprocess,os
root=Path(__file__).resolve().parents[3];kit=root/'drivers/Adreno740';out=root/'build/upstream-seven-tests/adreno';out.mkdir(parents=True,exist_ok=True)
inc=out/'include'
for n in ['IOKit/IOTypes.h','IOKit/IOReturn.h','IOKit/IOBufferMemoryDescriptor.h','IOKit/IOLib.h','kern/task.h','sys/resource_private.h','IOKit/IOMemoryDescriptor.h']:
 p=inc/n;p.parent.mkdir(parents=True,exist_ok=True);p.write_text('#include "XnuMemoryFixture.h"\n')
flags=['-O1','-g','-Wall','-Wextra','-Werror','-Wno-missing-designated-field-initializers','-fsanitize=address,undefined','-fno-omit-frame-pointer']
smmu=root/'kits/ArmSmmu4K';pm4=root/'kits/AdrenoPM4'
objects=[]
for src in [smmu/(s+'.c') for s in ['ArmSmmu4KContext','ArmSmmu4KProgram','ArmSmmu4KLive','ArmSmmu4KStreams']]+[pm4/'AdrenoPM4.c']:
 obj=out/(src.stem+'.o');subprocess.run(['clang','-std=c11',*flags,'-c',str(src),'-o',str(obj)],check=True);objects.append(obj)
common=[kit/(s+'.cpp') for s in ['NativeAdrenoMemory','NativeAdrenoSmmuMemory','NativeAdrenoVm','NativeAdrenoRing','NativeAdrenoSubmit','NativeAdrenoPreempt','NativeAdrenoUserClient','NativeAdrenoTimer','NativeAdrenoProfile']]+[kit/'tests/HostKernelHooks.cpp']
for src in common:
 obj=out/(src.stem+'.o');subprocess.run(['clang++','-std=c++23',*flags,*[str(v) for p in [inc,kit/'tests',kit,smmu,pm4] for v in ['-I',p]],'-c',str(src),'-o',str(obj)],check=True);objects.append(obj)
for name in ['test_submit','test_userclient','test_vm','test_maintenance','test_obs3_manifest']:
 binary=out/name
 cmd=['clang++','-std=c++23',*flags,*[str(v) for p in [inc,kit/'tests',kit,smmu,pm4] for v in ['-I',p]],str(kit/'tests'/f'{name}.cpp'),*[str(o) for o in objects],'-o',str(binary)]
 subprocess.run(cmd,check=True);run=subprocess.run([str(binary)],capture_output=True,text=True,env=dict(os.environ,ASAN_OPTIONS="detect_leaks=0"));(out/(name+'.log')).write_text(run.stdout+run.stderr);print(name,run.returncode,run.stdout[-2000:],run.stderr[-1500:],flush=True)
 if run.returncode:raise SystemExit(run.returncode)

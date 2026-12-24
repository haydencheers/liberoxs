#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# starts.py N USED_DISK: N starts, four at a time: new disks, used disks, core mode, 1, 2 and 4 processors; each must
# print its version and end with the code it was told to.
import subprocess,os,time,concurrent.futures as cf,sys
os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))); O='libernt/output-Clang-arm64-debug-liberoxs-O2'
def one(a):
    i,cpus,core,disk=a; n='st%d'%i; e=dict(os.environ,LIBEROXS_CPUS=str(cpus),LIBEROXS_TIMEOUT='40',LIBEROXS_LOG='0',LIBEROXS_DISK='build/%s.img'%n,LIBEROXS_DISK_KEEP='1',MallocNanoZone='0',LIBEROXS_RUN='cmd /c ver & exit 7')
    if core: e['LIBEROXS_CORE']='1'
    if not a[3].endswith(n+'.img'): subprocess.run(['cp','-c',disk,'build/%s.img'%n])
    t=time.time(); r=subprocess.run(['build/kstart',O+'/ntos/ntoskrnl.exe','build/ntoskrnl-liberoxs.syms'],stdin=subprocess.DEVNULL,capture_output=True,env=e)
    ok=r.returncode==7 and b'10.0.26100' in r.stdout
    if not ok: open('build/%s.bad'%n,'wb').write(r.stdout+r.stderr)
    os.remove('build/%s.img'%n); return cpus,core,disk[-12:],ok,time.time()-t
jobs=[(i,[1,2,4][i%3],(i//3)%2,[O+'/LiberNT.img',sys.argv[2]][(i//6)%4!=0]) for i in range(int(sys.argv[1]))]
res={}
with cf.ThreadPoolExecutor(4) as ex:
    for c,k,d,ok,t in ex.map(one,jobs): r=res.setdefault((c,'core' if k else 'normal'),[0,0,[]]); r[0]+=ok; r[1]+=1; r[2].append(t)
for k in sorted(res): print(k,'%d of %d'%(res[k][0],res[k][1]),'median %.2f s'%sorted(res[k][2])[len(res[k][2])//2])
bad=sum(r[1]-r[0] for r in res.values())
sys.exit(bad!=0)

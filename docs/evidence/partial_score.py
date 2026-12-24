#!/usr/bin/env python3
import sys,os,re,json,subprocess
JUDGE=os.path.join(os.path.dirname(os.path.abspath(__file__)),'judge-icount')
FAMS=['lmbench','libcbench','iozone','iperf','netperf','cyclictest']
def parse_serial(path):
    s=open(path,errors='ignore').read().replace('\x00','')
    groups={}
    # find each START ... END pair (non-greedy), allow duplicate end lines
    for m in re.finditer(r'#### OS COMP TEST GROUP START ([a-zA-Z0-9-]+) ####(.*?)#### OS COMP TEST GROUP END \1 ####', s, re.S):
        name=m.group(1); body=m.group(2)
        groups.setdefault(name, []).append(body)
    return groups
def score_arch(groups, arch):
    fams={f:0.0 for f in FAMS}; counts={f:0 for f in FAMS}
    for g in ['lmbench-glibc','lmbench-musl','libcbench-glibc','libcbench-musl','iozone-glibc','iozone-musl','iperf-glibc','iperf-musl','netperf-glibc','netperf-musl','cyclictest-glibc','cyclictest-musl']:
        bodies=groups.get(g, [])
        if not bodies: continue
        # concatenate if multiple (should be one)
        body='\n'.join(bodies)
        j=os.path.join(JUDGE,'judge_'+g+'.py')
        try:
            p=subprocess.run(['python3',j],input=body,text=True,capture_output=True,timeout=20)
            out=p.stdout.strip().splitlines()
            arr=json.loads(out[-1])
            s=sum(float(x.get('score',0)) for x in arr)
            fam=g.split('-')[0]
            fams[fam]+=s; counts[fam]+=1
        except Exception as e:
            print('ERR',g,arch,str(e)[:80], file=sys.stderr)
    return fams,counts
def main():
    rv=parse_serial(sys.argv[1]); la=parse_serial(sys.argv[2])
    frv,crv=score_arch(rv,'rv'); fla,cla=score_arch(la,'la')
    total=0
    print('FAMILY  rv      la      sum   groups')
    for f in FAMS:
        su=frv[f]+fla[f]; total+=su
        print(f'{f:10s} {frv[f]:7.2f} {fla[f]:7.2f} {su:7.2f}  {crv[f]}+{cla[f]}')
    print(f'PERF_TOTAL {total:.4f}  (fixed 2094 => {2094+total:.4f})')
if __name__=='__main__': main()

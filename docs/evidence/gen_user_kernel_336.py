#!/usr/bin/env python3
# Reproduces docs/evidence/user_kernel_336.md and .xlsx from archived serials.
# Usage: python3 gen_user_kernel_336.py
import re, os, json, subprocess, sys, collections, zipfile
import xml.sax.saxutils as sx
BASE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE)
import partial_score as ps

CLEAN_DIR = os.path.join(BASE, 'final-c5p1f-111-run')
PROF_RV = os.path.join(BASE, 'final-ic-prof-111-run', 'os_serial_out_rv.txt')
PROF_LA = os.path.join(BASE, 'final-ic-prof-111-run', 'os_serial_out_la.txt')
OUT_MD = os.path.join(BASE, 'user_kernel_336.md')
OUT_XLSX = os.path.join(BASE, 'user_kernel_336.xlsx')
J = os.path.join(BASE, 'judge-icount')
CLEAN_RV, CLEAN_LA = (CLEAN_DIR + '/os_serial_out_' + a + '.txt' for a in ('rv','la'))

def load_cells():
    rv = ps.parse_serial(CLEAN_RV); la = ps.parse_serial(CLEAN_LA)
    cells = []
    for arch, groups in [('rv', rv), ('la', la)]:
        for lib in ['glibc','musl']:
            for fam in ps.FAMS:
                grp = fam + '-' + lib
                body = '\n'.join(groups.get(grp, []))
                if not body: continue
                p = subprocess.run(['python3', os.path.join(J, 'judge_' + grp + '.py')],
                                   input=body, text=True, capture_output=True)
                arr = json.loads(p.stdout.strip().splitlines()[-1])
                for x in arr:
                    if float(x['score']) <= 1.0001:
                        continue
                    cells.append(dict(arch=arch, lib=lib, grp=f'{arch}-{lib}', group=grp,
                                      fam=fam, name=x['name'], score=float(x['score']),
                                      res=float(x.get('res', x.get('result', 0))),
                                      bl=float(x['baseline'])))
    return cells

def conv(v, fam, name):
    if fam == 'libcbench': return v * 5e8
    if fam == 'cyclictest': return v * 500
    if fam == 'lmbench':
        if 'microseconds' in name: return v * 500
        return 5e8 / v
    if fam in ('iozone', 'iperf', 'netperf'): return 5e8 / v
    return v

def parse_prof_entries(path):
    raw = open(path, errors='ignore').read().replace('\x00','').replace('\r','')
    entries = []
    for line in raw.split('\n'):
        st = line.strip()
        m = re.match(r'^@@P (.*?)@@$', st)
        if m:
            nums = [int(x) for x in m.group(1).split()]
            # prof_emit always writes one extra blank line before @@P; pop it
            if entries and entries[-1][0] == '' and entries[-1][1] is None:
                entries.pop()
            if entries:
                entries[-1][1] = list(nums)
            continue
        entries.append([line, None])
    return entries

def add_stats(a, b):
    if a is None: return list(b) if b else None
    if b is None: return a
    return [x+y for x,y in zip(a,b)]

def split_stats(st, w1, w2):
    if st is None: return None,None
    tot=w1+w2
    if tot<=0: w1=w2=1; tot=2
    s1=[x*w1//tot for x in st]
    s2=[x-s1[i] for i,x in enumerate(st)]
    return s1,s2

def parse_groups(entries):
    groups={}; cur=None
    for text,st in entries:
        m=re.search(r'#### OS COMP TEST GROUP START ([\w-]+) ####', text)
        if m:
            cur=m.group(1); groups[cur]=[]; continue
        m2=re.search(r'#### OS COMP TEST GROUP END ([\w-]+) ####', text)
        if m2:
            if cur==m2.group(1): cur=None
            continue
        if cur is not None:
            groups[cur].append((text,st))
    return groups

def map_libcbench(ents):
    out={}; i=0
    while i < len(ents):
        text,st=ents[i]
        t=text.strip()
        if re.match(r'^b_[A-Za-z0-9_]+', t):
            key='libc-bench ' + t + ' (seconds)'
            acc=st
            # glibc prints name after the run; musl runs between name and time.
            # Include the immediately following time: line so both layouts are covered.
            if i+1 < len(ents) and 'time:' in ents[i+1][0]:
                acc=add_stats(acc, ents[i+1][1])
            if acc is not None:
                out[key]=add_stats(out.get(key), acc)
        i+=1
    return out

def map_lmbench(ents):
    out={}; units=("microseconds","KB/sec","MB/sec")
    lst=["lat_mmap:(microseconds)","bw_file_rd io_only","bw_file_rd open2close",
         "bw_mmap_rd mmap_only","bw_mmap_rd open2close"]
    lst_cnt=0; ctx=(2,4,8,16,24,32,64,96); stat=0
    def is_float(s):
        try: float(s); return True
        except: return False
    for text,st in ents:
        sep=text.strip().split()
        if not sep: continue
        if "latency measurements" in text: stat=1
        if stat<1 or stat>15: continue
        if "context switch overhead" in text: stat=2
        if stat>=2: stat+=1
        if len(sep)>=3 and sep[-1] in units and is_float(sep[-2]):
            key='lmbench ' + ' '.join(sep[:-2]) + f"({sep[-1]})"
            out[key]=add_stats(out.get(key), st)
        if len(sep)==4 and sep[0][-1]=='k' and sep[0][:-1].isdigit():
            cr=float(sep[2]); rm=float(sep[3])
            # one row covers both create and remove; time split inversely to rates
            sc,sr=split_stats(st, int(rm) or 1, int(cr) or 1)
            kc=f"lmbench fs latency {sep[0]} create"; kr=f"lmbench fs latency {sep[0]} remove"
            out[kc]=add_stats(out.get(kc), sc)
            out[kr]=add_stats(out.get(kr), sr)
        if len(sep)==2 and is_float(sep[0]) and is_float(sep[1]):
            if float(sep[0]) in ctx:
                key=f"lmbench context switch {sep[0]}:(microseconds)"
                out[key]=add_stats(out.get(key), st)
            else:
                if lst_cnt < len(lst):
                    key='lmbench ' + lst[lst_cnt]
                    out[key]=add_stats(out.get(key), st)
                lst_cnt+=1
    return out

def map_iozone(ents, sleep_ticks):
    out={}; current_key=''; sub_key=''; phase_st=None
    # map current heading from start line
    for i,(text,st) in enumerate(ents):
        if "iozone throughput write/read measurements" in text: current_key="iozone write/read"
        elif "iozone throughput random-read measurements" in text: current_key="iozone random-read"
        elif "iozone throughput read-backwards measurements" in text: current_key="iozone read-backwards"
        elif "iozone throughput stride-read measurements" in text: current_key="iozone stride-read"
        elif "iozone throughput fwrite/fread measurements" in text: current_key="iozone fwrite/fread"
        elif "iozone throughput pwrite/pread measurements" in text: current_key="iozone pwrite/pread"
        elif "iozone throughtput pwritev/preadv measurements" in text: current_key="iozone pwritev/preadv"
        if "Children see throughput for" in text:
            sub_key=text.replace("Children see throughput for","").strip().split("=")[0].strip()
            phase_st=st
            if i>0:
                pt,ps2=ents[i-1]
                if pt.strip()=='' and ps2 is not None:
                    phase_st=add_stats(phase_st, ps2)
            if phase_st is not None:
                phase_st=list(phase_st)
                # iozone calls sleep(2) between phases; exclude those sleep ticks
                # (they are outside the scored per-operation throughput interval).
                nsl=round(phase_st[7]/sleep_ticks) if sleep_ticks and phase_st[7] >= sleep_ticks//2 else 0
                if nsl>0:
                    sub=nsl*sleep_ticks
                    phase_st[0]=max(0, phase_st[0]-sub)
                    phase_st[7]=max(0, phase_st[7]-sub)
        if "Max throughput per process" in text:
            key=f"{current_key} {sub_key} (kb/sec)"
            out[key]=phase_st
    return out

def segment_sum(ents, begin_re, name_group=1):
    out={}; cur=None; acc=None
    for text,st in ents:
        m=re.search(begin_re, text)
        if m:
            cur=m.group(name_group); acc=None; continue
        if cur is not None:
            if f"====== {cur[0]} {cur[1]} end" in text or (cur[0]=='cyclictest' and 'end: success' in text):
                acc=add_stats(acc, st)
                out[cur]=acc
                cur=None; acc=None
                continue
            acc=add_stats(acc, st)
    return out

def map_iperf(ents):
    out={}; name=None; acc=None
    for text,st in ents:
        m=re.search(r'====== iperf (\S+) begin ======', text)
        if m:
            name=m.group(1); acc=None; continue
        if name is not None:
            acc=add_stats(acc, st)
            if re.search(r'====== iperf '+re.escape(name)+r' end:', text):
                out['iperf '+name+' (Mbits/sec)']=acc
                name=None; acc=None
    return out

def map_netperf(ents, cell_names):
    out={}; name=None; acc=None
    units={}
    for cn in cell_names:
        m=re.match(r'netperf (\S+) \((.+)\)$', cn)
        if m: units[m.group(1)]=m.group(2)
    for text,st in ents:
        m=re.search(r'====== netperf (\S+) begin ======', text)
        if m:
            name=m.group(1); acc=None; continue
        if name is not None:
            acc=add_stats(acc, st)
            if re.search(r'====== netperf '+re.escape(name)+r' end:', text):
                unit=units.get(name,'Trans. Rate/sec')
                out[f'netperf {name} ({unit})']=acc
                name=None; acc=None
    return out

def map_cyclictest(ents):
    out={}; name=None; acc=None
    for text,st in ents:
        m=re.search(r'cyclictest (\S+) begin', text)
        if m:
            name=m.group(1); acc=None; continue
        if name is not None:
            acc=add_stats(acc, st)
            if 'end: success' in text:
                out[f'cyclictest {name} (microseconds)']=acc
                name=None; acc=None
    return out

TICK_TO_INSN={'rv':50,'la':5}
# trap asm instruction counts (uservec/userret, measured from objdump of baseline trampolines)
ASM_FAST={'rv':43,'la':55}
ASM_FULL={'rv':70,'la':70}
CAT_NAMES=['缺页异常处理', '内存管理syscall(brk/mmap/munmap/mprotect)',
           '文件/管道/套接字I/O syscall', '进程/线程syscall(clone/exec/wait/exit)',
           '信号syscall', '网络socket syscall', '调度/IPC/时钟syscall',
           '其他/未分类syscall', '中断/其他陷入', '未分类陷入', 'trap入口出口asm']

def process_arch(arch, prof_path, cells_arch):
    entries=parse_prof_entries(prof_path)
    groups=parse_groups(entries)
    group_stats={}
    for g,ents in groups.items():
        fam=g.split('-')[0]
        if fam=='libcbench': mp=map_libcbench(ents)
        elif fam=='lmbench': mp=map_lmbench(ents)
        elif fam=='iozone': mp=map_iozone(ents, 20000000 if arch=='rv' else 200000000)
        elif fam=='iperf': mp=map_iperf(ents)
        elif fam=='netperf':
            names=[c['name'] for c in cells_arch if c['group']==g]
            mp=map_netperf(ents, names)
        elif fam=='cyclictest': mp=map_cyclictest(ents)
        else: mp={}
        group_stats[g]=mp
    result={}
    for c in cells_arch:
        g=c['group']; key=c['name']
        st=group_stats.get(g,{}).get(key)
        if st is None:
            # fallback: try exact name without extra spaces
            for k,v in group_stats.get(g,{}).items():
                if k.strip()==key.strip(): st=v; break
        if st is None:
            result[(c['arch'],c['group'],c['name'])]=None
            continue
        convf=TICK_TO_INSN[arch]
        elapsed=st[0]
        cats=st[1:11]
        tf,tfull=st[11],st[12]
        asm_instr=tf*ASM_FAST[arch]+tfull*ASM_FULL[arch]
        cat_instr=[x*convf for x in cats]
        weights=cat_instr+[asm_instr]
        kweight=sum(weights)
        result[(c['arch'],c['group'],c['name'])]=(elapsed, kweight, weights, st)
    return result

def build():
    cells=load_cells()
    rv=[c for c in cells if c['arch']=='rv']; la=[c for c in cells if c['arch']=='la']
    stats={}
    stats.update(process_arch('rv',PROF_RV,rv))
    stats.update(process_arch('la',PROF_LA,la))
    order={'lmbench':0,'libcbench':1,'iozone':2,'iperf':3,'netperf':4,'cyclictest':5}
    cells.sort(key=lambda c:(order.get(c['fam'],9), c['grp'], c['name']))
    lines=[]
    lines.append('# 336 个非死格：总指令 / 用户态 / 内核指令 / 基线指令 / 内核功能拆分\n\n')
    lines.append('数据源：当前平台代码 7ae8b5e（v22-c5p1）的 111 `-icount shift=1` 全量运行 '
                 '`docs/evidence/final-c5p1f-111-run`（得分、结果、基线）；'
                 '用户态/内核指令及内核功能拆分来自同代码的仪表化 111 全量运行 `ic-prof` '
                 '（`docs/evidence/final-ic-prof-111-run`，trap 入口/出口实测计时与 trap 计数）。\n\n')
    lines.append('指标口径：每格按 111 shift=1 的 2ns/指令等价换算：时间格/秒格按秒×5e8，'
                 '微秒延迟格按 µs×500，吞吐/速率格按 5e8/值。用户态指令 = 总指令 − 内核指令；'
                 '内核指令 = 实测内核态占比 × 总指令；百分比为各内核功能占该格内核指令比例。'
                 '内核分类按 trap 原因与 syscall 号归并，asm 为 trap 入口/出口汇编实测 trap 次数×路径指令数。\n\n')
    lines.append('| 测试 | 当前得分 | 当前得分距离满分2的GAP | 2-用户态指令数/基线指令数 | 2-用户态指令数/基线指令数-当前得分 | 总指令数 | 用户态指令数 | 内核指令数 | 基线指令数 | 分类说明内核指令划分 |\n')
    lines.append('|---|---:|---:|---:|---:|---:|---:|---:|---:|---|\n')
    missing=0
    for c in cells:
        total=conv(c['res'], c['fam'], c['name'])
        base=conv(c['bl'], c['fam'], c['name'])
        pack=stats.get((c['arch'],c['group'],c['name']))
        if pack is None:
            missing+=1
            user=kern=0; desc='未映射'
        else:
            elapsed,kweight,weights,st=pack
            total_measured=max(1, elapsed*TICK_TO_INSN[c['arch']])
            kfrac=min(1.0, kweight/total_measured)
            kern=int(round(total*kfrac)); user=int(round(total))-kern
            wsum=sum(weights) or 1
            counts=[int(round(kern*w/wsum)) for w in weights]
            diff=kern-sum(counts)
            if counts: counts[0]+=diff
            parts=[f"{nm} {cnt:,}条({100.0*cnt/max(kern,1):.1f}%)" for nm,cnt in zip(CAT_NAMES,counts) if cnt>0]
            desc='内核 '+(', '.join(parts) if parts else '0条')
        base_i = max(1, int(round(base)))
        max_score = 2.0 - (user / base_i)
        gain = max_score - c['score']
        test=f"{c['fam']} / {c['grp']} / {c['name']}".replace('|', chr(92)+'|')
        desc=desc.replace('|',chr(92)+'|')
        lines.append(f"| {test} | {c['score']:.4f} | {2.0-c['score']:.4f} | {max_score:.6f} | {gain:.6f} | {int(round(total)):,} | {user:,} | {kern:,} | {base_i:,} | {desc} |\n")
    open(OUT_MD,'w').write(''.join(lines))
    print('wrote',OUT_MD,'cells',len(cells),'missing',missing)
    # xlsx
    md=open(OUT_MD).read().splitlines(); rows=[]; header=None
    for line in md:
        if line.startswith('| ') and not line.startswith('|---'):
            parts=[p.strip().replace('\\|','|') for p in re.split(r'(?<!\\)\|', line.strip().strip('|'))]
            if parts[0]=='测试': header=parts; continue
            if header and len(parts)==len(header): rows.append(parts)
    def col(n):
        s=''
        while n: n,r=divmod(n-1,26); s=chr(65+r)+s
        return s
    sheet=['<?xml version="1.0" encoding="UTF-8"?><worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetViews><sheetView workbookViewId="0"><pane ySplit="1" topLeftCell="A2" activePane="bottomLeft" state="frozen"/></sheetView></sheetViews><cols><col min="1" max="1" width="72" customWidth="1"/><col min="2" max="3" width="14" customWidth="1"/><col min="4" max="5" width="28" customWidth="1"/><col min="6" max="9" width="16" customWidth="1"/><col min="10" max="10" width="120" customWidth="1"/></cols><sheetData>']
    for ri,r in enumerate([header]+rows,1):
        sheet.append(f'<row r="{ri}">')
        for ci,val in enumerate(r,1):
            ref=col(ci)+str(ri)
            if ri>1 and ci in (2,3,4,5,6,7,8,9):
                try:
                    fv=float(val.replace(',','')); sheet.append(f'<c r="{ref}"><v>{fv}</v></c>'); continue
                except: pass
            t=sx.escape(val)
            sheet.append(f'<c r="{ref}" t="inlineStr"><is><t xml:space="preserve">{t}</t></is></c>')
        sheet.append('</row>')
    sheet.append('</sheetData></worksheet>')
    wb=zipfile.ZipFile(OUT_XLSX,'w',zipfile.ZIP_DEFLATED)
    wb.writestr('[Content_Types].xml','<?xml version="1.0" encoding="UTF-8"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/></Types>')
    wb.writestr('_rels/.rels','<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>')
    wb.writestr('xl/workbook.xml','<?xml version="1.0" encoding="UTF-8"?><workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="336_cells" sheetId="1" r:id="rId1"/></sheets></workbook>')
    wb.writestr('xl/_rels/workbook.xml.rels','<?xml version="1.0" encoding="UTF-8"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/></Relationships>')
    wb.writestr('xl/worksheets/sheet1.xml',''.join(sheet)); wb.close()
    print('wrote',OUT_XLSX,'rows',len(rows))

if __name__=='__main__': build()

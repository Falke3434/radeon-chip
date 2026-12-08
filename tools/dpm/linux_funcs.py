import re,sys,os
SRC=os.environ.get('LINUX_RADEON','/tmp/lx2')
FILES=['rv770_smc.c','cypress_dpm.c','rv740_dpm.c','r600_dpm.c','rv770_dpm.c','btc_dpm.c','ni_dpm.c','radeon_atombios.c','radeon_pm.c','si.c','si_smc.c','ni.c','r600.c','radeon_uvd.c','evergreen.c','radeon_display.c','radeon_asic.c','radeon_device.c','r100.c','radeon_ucode.c','vce_v1_0.c','r300.c']
def funcs(path):
    s=open(path).read()
    out={}
    for m in re.finditer(r'^([A-Za-z_][^\n;#]*?)?\b(\w+)\(([^;{]*?)\)\s*\n\{', s, re.M):
        name=m.group(2)
        if name in ('if','for','while','switch','return','sizeof'): continue
        start=m.start()
        if not m.group(1):   # type on the previous line
            prev=s.rfind('\n',0,start-1)+1
            if re.match(r'[A-Za-z_]', s[prev:start]) and ';' not in s[prev:start] and '}' not in s[prev:start]:
                start=prev
        me=re.compile(r'\n\};?\n').search(s, m.end()); end=me.end()
        out.setdefault(name,(start,end,s[start:end]))
    return out
DB={}
for f in FILES:
    for n,v in funcs(os.path.join(SRC,f)).items():
        DB.setdefault(n,(f,)+v)

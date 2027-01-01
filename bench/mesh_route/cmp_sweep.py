import json,sys
def load(p):
    d={}
    for l in open(p):
        r=json.loads(l)
        if 'args' in r: k=(r['inst'],r['args'])
        else:
            m=('lcg' if r.get('lcg') else '')+('+fair' if r.get('fair') else '')
            k=(r['inst'],r['enc'],m or 'cp')
        d[k]=r
    return d
o=load(sys.argv[1]); n=load(sys.argv[2])
print("| inst | enc | mode | old st | old s | new st | new s | flag |")
print("|---|---|---|---|---|---|---|---|")
for k in sorted(set(o)|set(n), key=str):
    a=o.get(k,{}); b=n.get(k,{})
    ta=a.get('solve_s'); tb=b.get('solve_s')
    f=''
    if ta is not None and tb is not None:
        if tb>1.5*ta+0.01: f='SLOWER'
        elif ta>1.5*tb+0.01: f='faster'
    if a.get('status')!=b.get('status'): f+=' STATUS'
    if b.get('check') not in (None,'OK','-'): f+=' CHECK:'+str(b.get('check'))
    print(f"| {' | '.join(map(str,k))} | {a.get('status','-')} | {ta} | {b.get('status','-')} | {tb} | {f} |")

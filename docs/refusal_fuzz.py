"""Random problems over three 4-bit variables, checked against enumeration.

Each seed is solved through a handle twice: on bit-blast (a 70-bit variable
added) and on CDCL. Checked: verdict, model, which soft constraints hold,
randc cycles, and dist membership (bit-blast only). Prints failures and totals.

    DVS_SOLVER_PATH=$PWD/build/lib python3 docs/refusal_fuzz.py <seed0> <seconds>
"""
import sys,time,random,itertools
import os
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
import refusal_probe as R
from dv_solve.builder import SolveProblemBuilder
from dv_solve import problem as P
from dv_solve.handle import SolveHandle
W=4
def val(r,d):
    if d==0 or r.random()<.3: return R.V(r.randrange(3)) if r.random()<.7 else R.K(r.randrange(16))
    k=r.choice(["+","-","*","&","|","^","~","neg","?",">>k","<<k","u/","s%","ext"])
    if k in("~","neg"): return (k,val(r,d-1))
    if k=="?": return (k,boo(r,d-1),val(r,d-1),val(r,d-1))
    if k in(">>k","<<k"): return (k[:2],val(r,d-1),R.K(r.randrange(4)))
    if k in("u/","s%"): return (k,val(r,d-1),R.K(r.randrange(1,16)))
    if k=="ext": return ("zx",("ext",val(r,d-1),2,1),W)
    return (k,val(r,d-1),val(r,d-1))
def boo(r,d):
    k=r.choice(["==","!=","<","<=",">",">=","s<","u<","in","inr"]+(["&&","||","!"] if d else []))
    if k in("&&","||"): return (k,boo(r,d-1),boo(r,d-1))
    if k=="!": return (k,boo(r,d-1))
    if k=="in": return (k,val(r,d),[R.K(r.randrange(16)) for _ in range(r.randrange(1,5))])
    if k=="inr": return (k,val(r,d),R.K(r.randrange(8)),R.K(r.randrange(6,16)))
    return (k,val(r,max(d,1)),val(r,d))
def go(seed,wide,mut=None):
    r=random.Random(seed)
    hard=[boo(r,2) for _ in range(r.randrange(1,4))]
    soft=[(boo(r,1),i+1) for i in range(r.randrange(0,4))]; r.shuffle(soft)
    randc=r.random()<.4; dist=r.random()<.4; ad=r.random()<.2
    if mut: hard,soft,randc,dist,ad=mut(hard,soft,randc,dist,ad)
    pts=[m for m in itertools.product(range(16),repeat=3) if all(R.ev(h,m,W,8) for h in hard) and (not ad or len(set(m))==3)]
    b=SolveProblemBuilder()
    for v in range(3): b.add_var(v,W,False,0,15)
    if wide:
        b.add_var(3,70,False,0,(1<<63)-1); b.add_constraint(b.expr_binary(P.BIN_NEQ,b.expr_var(3),b.expr_const_wide(0,70)))
    for h in hard: b.add_constraint(R.bld(b,h,W,8))
    for e,p in soft: b.add_soft_constraint(R.bld(b,e,W,8),p)
    if randc: b.set_var_kind(0,P.VAR_RANDC)
    if dist: b.add_dist(1,[dict(lo=2,hi=5,weight=3),dict(lo=9,hi=9,weight=5)])
    if ad: b.add_all_different([0,1,2])
    ok,why=b.validate(); assert ok,why
    h=SolveHandle(b.finalize_bytes(),vars=[(W,False)]*3+([(70,False)] if wide else []))
    held=set(); dom0={m[0] for m in pts}
    for s in range(1,8 if randc else 4):
        rc,v,_=h.randomize(seed*31+s)
        if not pts:
            assert rc==1,("SAT/ERR on unsat",rc); return "unsat"
        assert rc==0,("rc",rc,len(pts))
        m=(v[0],v[1],v[2]); assert m in pts,("bad model",m)
        cur=[p for p in pts if not(randc and p[0] in held)]
        if not cur: held=set(); cur=pts
        if randc: assert m[0] not in held,("randc repeat",m,held)
        for e,_p in sorted(soft,key=lambda t:t[1]):
            n=[p for p in cur if R.ev(e,p,W,8)]
            if n: cur=n
        assert m in cur,("soft",m,len(cur))
        if wide and dist and any(p[1] in(2,3,4,5,9) for p in cur if not randc or p[0]==m[0]): assert m[1] in (2,3,4,5,9),("dist",m)
        if randc:
            held.add(m[0])
            if len(held)==16: held=set()
    return "sat"
if __name__=="__main__":
    s=int(sys.argv[1]); end=time.time()+float(sys.argv[2]); n={}
    while time.time()<end:
        for w in (1,0):
            try: k=go(s,w)
            except AssertionError as e: k="FAIL %s %s"%("wide" if w else "cdcl",e.args[0][0] if isinstance(e.args[0],tuple) else e.args[0]); print(s,w,e) if n.get(k,0)<3 else None
            n[k]=n.get(k,0)+1
        s+=1
    print(n); sys.exit(any(k.startswith('FAIL') for k in n))

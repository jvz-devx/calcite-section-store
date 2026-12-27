import sys,re,collections
o,n=sys.argv[1:3]; sp=[float(x) for x in open(f"{o}/{n}.spans")]
rows=[]; un={}
for l in open(f"{o}/{n}.strace",errors="replace"):
    m=re.match(r"^(\d+)(?:<([^>]*)>)?\s+(\d+\.\d+) (.*)$",l)
    if not m: continue
    pid,name,t,rest=m[1],m[2],float(m[3]),m[4]
    if "<unfinished" in rest: un[pid]=(t,rest); continue
    d=re.search(r"<(\d+\.\d+)>$",rest)
    if rest.startswith("<... "):
        if pid not in un: continue
        t,call=un.pop(pid)
    else: call=rest
    ret=re.search(r"\) += (-?\d+)",rest)
    if not d: continue
    f=re.search(r"\((?:\d+<([^>]*)>|[^\"]*\"([^\"]*)\")",call); f=(f and (f[1] or f[2])) or "?"
    rows.append((t,float(d[1]),name,call.split("(")[0],re.sub(r"-?\d+","#",f.split("/run-25905/")[-1]),int(ret[1]) if ret else 0))
for k in range(0,len(sp)-1,2):
    a,b=sp[k],sp[k+1]; print(f"--- save {k//2+1}: {1000*(b-a):.0f} ms"); g={}
    for t,d,name,c,f,r in rows:
        if a<=t<=b:
            x=g.setdefault((name,c,f),[0,0,0,t-a,0]); x[0]+=1; x[1]+=d; x[2]+=max(r,0); x[4]=t+d-a
    for (name,c,f),x in sorted(g.items(),key=lambda z:-z[1][1])[:14]: print(f"  {name or '?':14} {c:10} {f[-60:]:60} n={x[0]:5} {1000*x[1]:7.1f} ms {x[2]/1e6:7.2f} MB  from {1000*x[3]:.0f} to {1000*x[4]:.0f}")

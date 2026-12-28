"""field.py: per film pair, both directions. Vectors in px of the HALF picture (1920x1080), blocks of 4 half px (8 px at 4K). Start: NVIDIA cells (stand-in for the engine field, which starts from them too).
Search methods as in MVTools (GPL 2 or later: PlaneOfBlocks, MVRecalculate): neighbours' vectors as guesses, a new vector must be clearly better, pull to the neighbours that weakens where the guess fits badly, smaller blocks in passes.
Everything is fixed loops and reads (gather)."""
import os,torch; Fn=torch.nn.functional; dev="cuda"
N8=[(j,i) for j in(-1,0,1) for i in(-1,0,1) if i or j]; N9=[(0,0)]+N8
def shift(z,j,i):
    m=max(abs(j),abs(i))
    if m==0: return z
    return Fn.pad(z[None],(m,)*4,mode="replicate")[0][:,m+j:m+j+z.shape[1],m+i:m+i+z.shape[2]]
def bil(M,x,y,mode="bilinear"): H,W=M.shape[-2:]; return Fn.grid_sample(M[None],torch.stack([x*2/W-1,y*2/H-1],-1)[None],mode=mode,padding_mode="border",align_corners=False)[0]
def near(Z,x,y): h,w=Z.shape[-2:]; return Z[:,(y/4).floor().long().clamp(0,h-1),(x/4).floor().long().clamp(0,w-1)]
WT=(1.,.7,.7)
PLAIN,UNPROVEN=10.,float(os.environ.get('UNP','8'))
class Level:
    def __init__(s,I,J,P,win,st):
        s.I,s.J,s.P=I,J,P; H,W=I.shape[-2:]; s.H,s.W=H,W; s.h,s.w=-(-H//P),-(-W//P); s.cy,s.cx=torch.meshgrid(torch.arange(s.h,device=dev)*P+P/2.,torch.arange(s.w,device=dev)*P+P/2.,indexing="ij"); o=torch.arange(-win/2+st/2,win/2,st,device=dev); s.n=len(o)
        s.X=(s.cx[:,None,:,None]+o[None,None,None,:]).expand(s.h,s.n,s.w,s.n).reshape(s.h*s.n,-1); s.Y=(s.cy[:,None,:,None]+o[None,:,None,None]).expand(s.h,s.n,s.w,s.n).reshape(s.h*s.n,-1); s.k=torch.tensor(WT,device=dev)[:,None,None]; s.a=bil(I,s.X,s.Y); q=s.a[0].reshape(s.h,s.n,s.w,s.n); s.flat=torch.exp(-((q.amax((1,3))-q.amin((1,3)))/PLAIN)**2)*UNPROVEN      # nothing to see in the block: a long motion there is not proven
    def sad(s,v):
        u=v.repeat_interleave(s.n,-2).repeat_interleave(s.n,-1); x,y=s.X+u[0],s.Y+u[1]; d=((s.a-bil(s.J,x,y)).abs()*s.k).sum(0).clamp(max=200); ins=((x>0)&(x<s.W)&(y>0)&(y<s.H)).float(); f=lambda q:q.reshape(s.h,s.n,s.w,s.n).mean((1,3)); n=f(ins); return f(d*ins)/n.clamp(min=.2)+(1-n)*70+s.flat*((v.norm(dim=0)-24)/32).clamp(0,1)
    def at(s,Z,P,dy=0,dx=0): return Z[:2,((s.cy+dy)/P).floor().long().clamp(0,Z.shape[1]-1),((s.cx+dx)/P).floor().long().clamp(0,Z.shape[2]-1)]
def settle(L,cands,lam,pnew,rounds,small):
    C=torch.stack([L.sad(v) for v in cands]); V=torch.stack(cands); J,I=torch.meshgrid(torch.arange(L.h,device=dev),torch.arange(L.w,device=dev),indexing="ij"); k=C.argmin(0); cur,best=V[k,:,J,I].permute(2,0,1),C.gather(0,k[None])[0]
    for _ in range(rounds):
        nb=torch.stack([shift(cur,j,i) for j,i in N8]); w=1/(torch.stack([shift(best[None],j,i)[0] for j,i in N8])+8); ws=w.sum(0); ll=lam*20/(20+best)
        bc,bv,bs=None,None,None
        for q in range(len(cands)+8):
            v=V[q] if q<len(cands) else nb[q-len(cands)]; c=C[q] if q<len(cands) else L.sad(v); t=c*(1+pnew*(q<len(cands)))+ll*(((v-nb).norm(dim=1).clamp(max=12)*w).sum(0)/ws)
            if bc is None: bc,bv,bs=t,v.clone(),c.clone()
            else: g=t<bc; bc=torch.where(g,t,bc); bv=torch.where(g[None],v,bv); bs=torch.where(g,c,bs)
        cur,best=bv,bs
    for st in small:
        D=[(0,0),(st,0),(-st,0),(0,st),(0,-st)]; c=torch.stack([L.sad(cur+torch.tensor(d,dtype=torch.float32,device=dev)[:,None,None])*(1+(pnew if any(d) else 0)) for d in D]); k=c.argmin(0); cur=cur+torch.tensor(D,dtype=torch.float32,device=dev)[k].permute(2,0,1); best=c.gather(0,k[None])[0]
    return cur,best
def search(I,J,F,G,lam=.7,pnew=.08,wide=()):
    """I -> J. F: start field I->J in cells of 8 half px (half px), G: J->I. returns (3,270,480): vector, error"""
    L=Level(I,J,16,16,2); c=[L.at(F,8,8*j,8*i) for j in range(-5,6) for i in range(-5,6)]+[-L.at(G,8,12*j,12*i) for j,i in N9]; c+=[L.at(F,8,8*j*r,8*i*r) for r in wide for j,i in N8]; v,_=settle(L,c,lam,pnew,1,())
    L=Level(I,J,8,12,1); c=[L.at(v,16,16*j,16*i) for j,i in N9]+[L.at(F,8,8*j,8*i) for j,i in N9]; v2,_=settle(L,c,lam,pnew,2,(1.,.5))
    L=Level(I,J,4,7,1); c=[L.at(v2,8,8*j,8*i) for j,i in N9]; v3,b=settle(L,c,lam,pnew,3,(.5,.25))
    return torch.cat([v3,b[None]])
WEAK=65.      # found again and pointing back, but changed (cloth, turning): still seen, with less weight
def seen(F,G):
    """0..1 per block of F: found again in the other picture and there pointing back"""
    H,W=F.shape[-2:]; y,x=torch.meshgrid(torch.arange(H,device=dev)*4+2.,torch.arange(W,device=dev)*4+2.,indexing="ij"); x2,y2=x+F[0],y+F[1]; ins=((x2>0)&(x2<W*4)&(y2>0)&(y2<H*4)).float(); tol=1.+.06*F[:2].norm(dim=0)
    e=torch.stack([(F[:2]+near(G,x2+4*i,y2+4*j)[:2]).norm(dim=0) for j,i in((0,0),(0,1),(0,-1),(1,0),(-1,0))]).amin(0); return torch.exp(-(e/tol)**2)*torch.maximum(torch.exp(-(F[2]/45)**2),.5*(F[2]<WEAK))*ins
def fill(F,s,prev,sprev,I):
    """places not seen in the other picture: their motion comes from the pair on the other side (prev = field towards the frame before / after, sprev = seen there), snapped to a motion that is really present around here.
    no such pair: the motion of the sure place around that looks most alike"""
    H,W=F.shape[-2:]; hid=s<.35; low=Fn.avg_pool2d(I[None],4)[0][:,:H,:W]; want=-prev[:2] if prev is not None else torch.zeros_like(F[:2]); ok=(sprev>.5) if prev is not None else torch.zeros_like(hid)
    ok0=ok
    if ok.any():      # small holes of the pair before: sure value of the 8 around
        for r in(1,2,4,8):
            for j,i in N8: g=~ok&(shift(ok[None].float(),j*r,i*r)[0]>.5)&((shift(low,j*r,i*r)-low).abs().sum(0)<40); want=torch.where(g[None],shift(want,j*r,i*r),want); ok=ok|g
    bc=torch.full((H,W),1e9,device=dev); bv=F[:2].clone(); lc=torch.full((H,W),1e9,device=dev); lv=F[:2].clone()
    for r in(1,2,4,8,16,32,64):
        for j,i in N8:
            v,q,l=shift(F[:2],j*r,i*r),shift(s[None],j*r,i*r)[0],shift(low,j*r,i*r); t=(v-want).norm(dim=0)+.02*r+(q<.6)*1e6; g=t<bc; bc=torch.where(g,t,bc); bv=torch.where(g[None],v,bv); t=(l-low).abs().sum(0)+1.*r**.5+(q<.6)*1e6; g=t<lc; lc=torch.where(g,t,lc); lv=torch.where(g[None],v,lv)
    lim=2+.15*want.norm(dim=0); v=torch.where((bc<lim)[None],bv,want); v=torch.where(ok[None],v,torch.where((lc<1e5)[None],lv,F[:2])); known=torch.where(ok,1.,.5)
    return torch.where(hid[None],v,F[:2]),hid,known,want,ok0
def again(I,J,F,G,hF,hG,sF,sG):
    """filled places that DO fit the other picture were only badly measured (flat, noisy), not hidden: they count as seen. F, G filled"""
    r=[]
    for X,Z,h,s0,P,Q in((F,G,hF,sF,I,J),(G,F,hG,sG,J,I)):
        e=Level(P,Q,4,7,1).sad(X); s=seen(torch.cat([X,e[None]]),Z); s=torch.where(h,s,s0); r.append((s,h&(s<.35),e))
    return r
def ring(rs):
    for r in rs:
        for j,i in N8: yield (j*r,i*r) if i==0 or j==0 or r<3 else (round(j*r*.7),round(i*r*.7))
def votes(F,hid,sure,G,sG):
    """who is in front? A place p of A that is hidden in B shows it: its motion v is BEHIND the motion u that B shows where p should have come. Every block sums the votes around it: + for its own motion among the u, - among the v. sure = the hidden place really goes with v (seen in the picture before)
    also: share of the wide surroundings that moves alike"""
    H,W=F.shape[-2:]; y,x=torch.meshgrid(torch.arange(H,device=dev)*4+2.,torch.arange(W,device=dev)*4+2.,indexing="ij"); v=F[:2]; x2,y2=x+v[0],y+v[1]; ins=(x2>0)&(x2<W*4)&(y2>0)&(y2<H*4); u=-near(G,x2,y2)[:2]; gs=near(sG[None],x2,y2)[0]
    far=(u-v).norm(dim=0)>2+.1*v.norm(dim=0); vote=hid*sure*ins*gs*far; z=torch.zeros(H,W,device=dev); n=torch.zeros(H,W,device=dev); lim=1.5+.1*v.norm(dim=0); same=torch.zeros(H,W,device=dev); m=0
    for jj,ii in ring((1,2,4,7,12,20,40)):
        vs=shift(v,jj,ii); q=((vs-v).norm(dim=0)<lim).float(); same+=q; m+=1
        if max(abs(jj),abs(ii))<=20: vt=shift(vote[None],jj,ii)[0]; p=((shift(u,jj,ii)-v).norm(dim=0)<lim).float(); z+=vt*(p-q); n+=vt*(p+q)
    return torch.stack([z,n]),same/m
def spread(F,Z,sf,big=.35):
    """the same thing moves alike: votes are shared along it, wider in every pass"""
    v=F[:2]; lim=1.5+.1*v.norm(dim=0)
    for r in(1,2,4,8,16,32):
        a=Z.clone(); w=torch.ones_like(Z[0])
        for jj,ii in ring((r,)): q=((shift(v,jj,ii)-v).norm(dim=0)<lim).float(); a+=q*shift(Z,jj,ii); w+=q
        Z=a/w
    c=Z[1]/(Z[1]+.3); return c*Z[0]/(Z[1]+1e-6)+(1-c)*big*(1-2*sf)
def other(F,G,Z,Zo):
    """votes of the same thing in the other picture come along"""
    H,W=F.shape[-2:]; y,x=torch.meshgrid(torch.arange(H,device=dev)*4+2.,torch.arange(W,device=dev)*4+2.,indexing="ij"); x2,y2=x+F[0],y+F[1]; ok=((near(G,x2,y2)[:2]+F[:2]).norm(dim=0)<2+.1*F[:2].norm(dim=0))&(x2>0)&(x2<W*4)&(y2>0)&(y2<H*4); return Z+ok*near(Zo,x2,y2)
def soft3(P): return Fn.avg_pool2d(Fn.pad(P[None],(1,)*4,mode="replicate"),3,1)[0]
def labels1(I,J,K,F,want,ok,bias=3.,cross=False):
    """labels in the cheap form: ONE softened sample per guess"""
    I,J=soft3(I),soft3(J); K=soft3(K) if K is not None else None; H,W=I.shape[-2:]; Y,X=torch.meshgrid(torch.arange(H,device=dev)+.5,torch.arange(W,device=dev)+.5,indexing="ij"); wt=torch.tensor([1.,.7,.7],device=dev)[:,None,None]; up=lambda z:z.repeat_interleave(4,-2).repeat_interleave(4,-1)[...,:H,:W]; bc=torch.full((H,W),1e9,device=dev); bv=torch.zeros(2,H,W,device=dev); be=bc.clone(); own=up(F[:2])
    def diff(M,v): x,y=X+v[0],Y+v[1]; ins=(x>0)&(x<W)&(y>0)&(y<H); return torch.where(ins,((I-bil(M,x,y)).abs()*wt).sum(0).clamp(max=150),torch.full_like(x,60.))
    for j,i in (CROSS if cross else N9):
        v=up(shift(F[:2],j,i)); d=diff(J,v)
        if K is not None: d=torch.where(up(shift(ok[None].float(),j,i))[0]>.5,torch.minimum(d,diff(K,-up(shift(want,j,i)))),d)
        t=d+(bias+1)*((v-own).norm(dim=0)/3).clamp(max=1); g=t<bc; bc=torch.where(g,t,bc); be=torch.where(g,d,be); bv=torch.where(g[None],v,bv)
    return bv,be
def labels(I,J,K,F,want,ok,bias=3.,agg=5,wide=1):
    """per half pixel: which of the motions of the blocks around it does this pixel really have? It must be found again in the next picture J (motion F) or in the one before K (motion want): cost = the smaller of the two differences. returns vector (2,H,W), cost"""
    H,W=I.shape[-2:]; Y,X=torch.meshgrid(torch.arange(H,device=dev)+.5,torch.arange(W,device=dev)+.5,indexing="ij"); wt=torch.tensor([1.,.7,.7],device=dev)[:,None,None]; up=lambda z:z.repeat_interleave(4,-2).repeat_interleave(4,-1)[...,:H,:W]
    bc=torch.full((H,W),1e9,device=dev); bv=torch.zeros(2,H,W,device=dev); be=bc.clone(); own=up(F[:2])
    def diff(M,v):
        x,y=X+v[0],Y+v[1]; ins=(x>0)&(x<W)&(y>0)&(y<H); return torch.where(ins,((I-bil(M,x,y)).abs()*wt).sum(0).clamp(max=150),torch.full_like(x,60.))
    for j in range(-wide,wide+1):
        for i in range(-wide,wide+1):
            v=up(shift(F[:2],j,i)); d=diff(J,v)
            if K is not None: d=torch.where(up(shift(ok[None].float(),j,i))[0]>.5,torch.minimum(d,diff(K,-up(shift(want,j,i)))),d)
            d=Fn.avg_pool2d(Fn.pad(d[None,None],(agg//2,)*4,mode="replicate"),agg,1)[0,0]; far=((v-own).norm(dim=0)/3).clamp(max=1); t=d+bias*far+1.*far*(abs(j)+abs(i))/2; g=t<bc; bc=torch.where(g,t,bc); be=torch.where(g,d,be); bv=torch.where(g[None],v,bv)
    return bv,be
NCAND=int(os.environ.get('NCAND','5'))
def clean(V,I,passes=(3,2,1),ct=20.):
    """vector median (as MVTools takes it of its candidates) of 9 labels around; pixels that look alike count more: single crumbs go, outlines follow the picture"""
    wt=torch.tensor([1.,.7,.7],device=dev)[:,None,None]
    for r in passes:
        N=[(shift(V,j*r,i*r),torch.exp(-((shift(I,j*r,i*r)-I).abs()*wt).sum(0)/ct)+.02) for j,i in N9]; lim=2+.08*V.norm(dim=0); bc=None
        for q,_ in N[:NCAND]:
            c=sum(w*((q-n).norm(dim=0)/lim).clamp(max=1) for n,w in N)
            if bc is None: bc,bv=c,q.clone()
            else: g=c<bc-1e-4; bc=torch.where(g,c,bc); bv=torch.where(g[None],q,bv)
        V=bv
    return V
def refill(F,hid,ok,z,s,I,o_c=float(os.environ.get("OC","30"))):
    """seen neither in the other picture nor on the far side (passes behind something at once): motion of something seen around here that looks alike and lies BEHIND"""
    H,W=F.shape[-2:]; low=Fn.avg_pool2d(I[None],4)[0][:,:H,:W]; bc=torch.full((H,W),1e9,device=dev); bv=F[:2].clone()
    for r in(1,2,4,8,16,32,64):
        for j,i in N8:
            t=(shift(low,j*r,i*r)-low).abs().sum(0)/o_c+1.*shift(z[None],j*r,i*r)[0]+.015*r+(shift(s[None],j*r,i*r)[0]<.6)*1e6; g=t<bc; bc=torch.where(g,t,bc); bv=torch.where(g[None],shift(F[:2],j*r,i*r),bv)
    u=hid&~ok&(bc<1e5); return torch.where(u[None],bv,F[:2]),u
def doubt(X,s,prev,sprev):
    """a thing does not suddenly move quite differently: where the pair on the other side surely says something else, and more of the surroundings move like that, the match found now is another thing that looks the same (second post, next digit)"""
    want=-prev[:2]; l=torch.maximum(want.norm(dim=0),X[:2].norm(dim=0)); d=(sprev>.6)&(s>.35)&((X[:2]-want).norm(dim=0)>6+.35*l); share=float((d.float().sum()/((sprev>.6)&(s>.35)).float().sum().clamp(min=1)))
    if share>.3: return X,torch.zeros_like(d)      # everything changed its speed: no judgement
    lw,lx=2+.15*want.norm(dim=0),2+.15*X[:2].norm(dim=0); a=torch.zeros_like(s); b=torch.zeros_like(s)
    for jj,ii in ring((3,6,10,16,26,40)): v,q=shift(X[:2],jj,ii),shift(s[None],jj,ii)[0]>.35; a+=q*((v-want).norm(dim=0)<lw); b+=q*((v-X[:2]).norm(dim=0)<lx)
    d=d&(a>1.5*b+1); return torch.cat([torch.where(d[None],want,X[:2]),torch.where(d,99.,X[2])[None]]),d
CROSS=[(0,0),(0,1),(1,0),(0,-1),(-1,0)]
def lean(I,J,F,G,F2=None,G2=None,lam=5.,pnew=.15,wide=(8,13,22,36)):
    """the same search in the form that fits the budget: 16 samples per block on a slightly softened picture, far fewer guesses, one round"""
    soft=lambda P,k:Fn.avg_pool2d(Fn.pad(P[None],(k//2,)*4,mode="replicate"),k,1,count_include_pad=False)[0][:,:P.shape[1],:P.shape[2]]; I3,J3=soft(I,3),soft(J,3); I5,J5=soft(I,5),soft(J,5)
    L=Level(I5,J5,16,16,4); c=[L.at(F,8)]+[L.at(F,8,8*j*r,8*i*r) for r in (1,2,4)+tuple(wide) for j,i in N8]+[-L.at(G,8,12*j,12*i) for j,i in CROSS]; c+=([L.at(F2,8)]+[L.at(F2,8,8*j*r,8*i*r) for r in(1,3) for j,i in N8]+[-L.at(G2,8)]) if F2 is not None else []; v,_=settle(L,c,lam,pnew,1,())
    L=Level(I3,J3,8,12,3); c=[L.at(v,16,16*j,16*i) for j,i in N9]+[L.at(F,8,8*j,8*i) for j,i in CROSS]; v2,_=settle(L,c,lam,pnew,1,(1.,))
    L=Level(I3,J3,4,8,2); c=[L.at(v2,8,8*j,8*i) for j,i in N9]; v3,b=settle(L,c,lam,pnew,1,(.5,.25))
    return torch.cat([v3,b[None]])

def moved(I,J,F,G,extra=None,off=False,lam=5.,pnew=.15,wide=(8,13,22,36)):
    """lean search with the owner's moved grid: blocks half a block further in every other pair; extra = result of the pair before (its grid lay the other way), carried along, as one more guess"""
    soft=lambda P,k:Fn.avg_pool2d(Fn.pad(P[None],(k//2,)*4,mode="replicate"),k,1,count_include_pad=False)[0]; I3,J3=soft(I,3),soft(J,3); I5,J5=soft(I,5),soft(J,5)
    def lv(a,b,P,win,st):
        L=Level(a,b,P,win,st)
        if off: L.X=L.X+P/2; L.Y=L.Y+P/2; L.cx=L.cx+P/2; L.cy=L.cy+P/2; L.a=bil(a,L.X,L.Y); q_=L.a[0].reshape(L.h,L.n,L.w,L.n); L.flat=torch.exp(-((q_.amax((1,3))-q_.amin((1,3)))/PLAIN)**2)*UNPROVEN
        return L
    ex=lambda L:[near(extra,L.cx,L.cy)[:2]] if extra is not None else []; o=.5 if off else 0.; at=lambda L,Z,P,dy=0,dx=0:Z[:2,((L.cy+dy)/P-o).floor().long().clamp(0,Z.shape[1]-1),((L.cx+dx)/P-o).floor().long().clamp(0,Z.shape[2]-1)]
    L=lv(I5,J5,16,16,4); c=[L.at(F,8)]+[L.at(F,8,8*j*r,8*i*r) for r in (1,2,4)+tuple(wide) for j,i in N8]+[-L.at(G,8,12*j,12*i) for j,i in CROSS]+ex(L); v,_=settle(L,c,lam,pnew,1,())
    L=lv(I3,J3,8,12,3); c=[at(L,v,16,16*j,16*i) for j,i in N9]+[L.at(F,8,8*j,8*i) for j,i in CROSS]+ex(L); v2,_=settle(L,c,lam,pnew,1,(1.,))
    L=lv(I3,J3,4,8,2); c=[at(L,v2,8,8*j,8*i) for j,i in N9]+ex(L); v3,b=settle(L,c,lam,pnew,1,(.5,.25)); R=torch.cat([v3,b[None]])
    if off:      # back to the usual grid: of the four moved blocks that touch a block, the one that fits best
        N=[shift(R,j,i) for j in(-1,0) for i in(-1,0)]; k=torch.stack([q[2] for q in N]).argmin(0); J_,I_=torch.meshgrid(torch.arange(L.h,device=dev),torch.arange(L.w,device=dev),indexing="ij"); R=torch.stack(N)[k,:,J_,I_].permute(2,0,1)
    return R

# ---- arms for the owner's moved grid: coarse (16 px at 4K), grid half a block (8 px) further in every other pair, the other grid's result carried along; finer only where needed
def lv_(a,b,P,win,st,off):
    L=Level(a,b,P,win,st)
    if off: L.X=L.X+off; L.Y=L.Y+off; L.cx=L.cx+off; L.cy=L.cy+off; L.a=bil(a,L.X,L.Y); q_=L.a[0].reshape(L.h,L.n,L.w,L.n); L.flat=torch.exp(-((q_.amax((1,3))-q_.amin((1,3)))/PLAIN)**2)*UNPROVEN
    return L
def coarse(I3,J3,I5,J5,F,G,extra,off,lam=5.,pnew=.15,wide=(8,13,22,36)):
    """32 and 16 px steps of the lean search. off in half px (0 or 4). returns 16 px field (vector, error) on its own grid"""
    ex=lambda L:[near(extra,L.cx,L.cy)[:2]] if extra is not None else []; at=lambda L,Z,P,dy=0,dx=0:Z[:2,((L.cy+dy-off)/P).floor().long().clamp(0,Z.shape[1]-1),((L.cx+dx-off)/P).floor().long().clamp(0,Z.shape[2]-1)]
    L=lv_(I5,J5,16,16,4,off); c=[L.at(F,8)]+[L.at(F,8,8*j*r,8*i*r) for r in (1,2,4)+tuple(wide) for j,i in N8]+[-L.at(G,8,12*j,12*i) for j,i in CROSS]+ex(L); v,_=settle(L,c,lam,pnew,1,())
    L=lv_(I3,J3,8,12,3,off); c=[at(L,v,16,16*j,16*i) for j,i in N9]+[L.at(F,8,8*j,8*i) for j,i in CROSS]+ex(L); v2,b=settle(L,c,lam,pnew,1,(1.,.5)); return torch.cat([v2,b[None]])
def cells(Z,off):
    """16 px field on its grid -> 8 px cells (each cell lies in exactly one block)"""
    y,x=torch.meshgrid(torch.arange(270,device=dev)*4+2.-off,torch.arange(480,device=dev)*4+2.-off,indexing="ij"); return Z[:,(y/8).floor().long().clamp(0,Z.shape[1]-1),(x/8).floor().long().clamp(0,Z.shape[2]-1)]
def arms(I,J,F,G,eF,eG,off,arm,sel=None,cap=None):
    """both directions. arm b: 16 px, fixed grid; c: moved grid + the better of this grid and the carried result per 8 px cell; d: c, and the 8 px step in chosen 16 px blocks. returns fields of 8 px cells, chosen cells"""
    s3=lambda P,k:Fn.avg_pool2d(Fn.pad(P[None],(k//2,)*4,mode="replicate"),k,1,count_include_pad=False)[0]; I3,J3,I5,J5=s3(I,3),s3(J,3),s3(I,5),s3(J,5); o=4 if off and arm!="b" else 0
    if arm=="b": eF=eG=None
    C=[coarse(I3,J3,I5,J5,F,G,eF,o),coarse(J3,I3,J5,I5,G,F,eG,o)]; R=[]; ch=[]; cur=[cells(c,o) for c in C]
    for n,(a,b,e) in enumerate(((I3,J3,eF),(J3,I3,eG))):
        L=Level(a,b,4,8,2); v=cur[n][:2]; c0=L.sad(v); r=v; c=c0
        if arm!="b" and e is not None: c1=L.sad(e[:2]); k=c1<c0*.95; r=torch.where(k[None],e[:2],v); c=torch.where(k,c1,c0)      # pick, never average
        R.append(torch.cat([r,c[None]]))
    if arm[0]!="d": return R[0],R[1],None
    for n,(a,b,e) in enumerate(((I3,J3,eF),(J3,I3,eG))):
        r,ot=R[n],R[1-n]; v=r[:2]; l=1.5+.06*v.norm(dim=0); y,x=torch.meshgrid(torch.arange(270,device=dev)*4+2.,torch.arange(480,device=dev)*4+2.,indexing="ij"); poor=r[2]>14; nb=torch.stack([(shift(v,2*j,2*i)-v).norm(dim=0)>l for j,i in N8]).any(0); back=(near(ot,x+v[0],y+v[1])[:2]+v).norm(dim=0)>l; grid=(e[:2]-cur[n][:2]).norm(dim=0)>l if e is not None else torch.ones_like(poor)
        crit=dict(poor=poor,nb=nb,back=back,grid=grid); m=torch.stack([crit[q] for q in (sel or "nb,back,grid,poor").split(",")]).any(0); m=Fn.max_pool2d(m.float()[None,None],2,2)[0,0]>0      # 16 px blocks
        if cap: pr=Fn.max_pool2d((nb*2.+back+grid+r[2]/60)[None,None],2,2)[0,0]*m; k=int(cap*m.numel()); m=m&(pr>=pr.flatten().topk(max(k,1))[0][-1])
        m=m.repeat_interleave(2,0).repeat_interleave(2,1); L=Level(a,b,4,8,2); c=[shift(v,2*j,2*i) for j,i in N9]+([e[:2]] if e is not None else []); f,q=settle(L,c,5.,.15,1,(.5,.25)); ch.append(m); R[n]=torch.where(m[None],torch.cat([f,q[None]]),r); crit["m"]=m; ch[-1]=crit
    return R[0],R[1],ch

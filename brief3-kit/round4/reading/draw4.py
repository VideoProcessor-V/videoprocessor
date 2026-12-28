"""draw4.py: round 1 (draw2) everywhere; only where its picture really BREAKS (false seams: a step that neither side has at its place in the film frame) the soft path: overlapped local windows of the decisions right around, both frames, weighted by fit - a thing stays as long as decisions for it are there; coarse picture only, the fine detail from one frame along one motion"""
import torch; import draw2; from field import bil,N8,shift; Fn=torch.nn.functional; dev="cuda"
P0=dict(soft=1,vm=0,vl=8.,vs=1,pw=2,dl=17,nc=17,still=0,b0=.04,b1=.1,st=18.,kb=17,rad=(8,20),tauf=30.,lk=9)
ss=lambda a,b,x:((x-a)/(b-a)).clamp(0,1)**2*(3-2*((x-a)/(b-a)).clamp(0,1)); bx=lambda z,k:Fn.avg_pool2d(Fn.pad(z[None],(k//2,)*4,mode="replicate"),k,1)[0]
def false_seams(L,a,b,i,s,X,Y,st):
    """0..1 per half pixel: strength of steps between different motions that are in neither film frame"""
    v,src=i["v"],i["src"]; k=torch.tensor([1.,.5,.5],device=dev)[:,None,None]; t=torch.where(src,1-s,-s); x,y=X+t*v[0],Y+t*v[1]; out=torch.zeros_like(v[0])
    at=lambda dx,dy:torch.where(src,bil(b,x+dx,y+dy),bil(a,x+dx,y+dy)); here=at(0,0)
    for dy,dx in((0,1),(1,0)):
        n=lambda z:shift(z,dy,dx); df=((n(v)-v).norm(dim=0)>1.5)|(n(src[None].float())[0]!=src)
        step=((n(L)-L).abs()*k).sum(0); mine=((at(dx,dy)-here).abs()*k).sum(0); m2=((at(2*dx,2*dy)-here).abs()*k).sum(0); th=((n(here)-n(at(-dx,-dy))).abs()*k).sum(0); th2=((n(here)-n(at(-2*dx,-2*dy))).abs()*k).sum(0)
        er=2*t.abs()*(n(v)-v).norm(dim=0); er=torch.where(n(src[None].float())[0]!=src,torch.maximum(er,2*torch.maximum(t.abs(),1-t.abs())*(n(v)-v).norm(dim=0)),er); size=((er-2)/8).clamp(0,1)      # possible error in 4K px: motions 1 px apart need no softness, 60 px apart may
        out=torch.maximum(out,size*df*((step-1.3*torch.maximum(torch.maximum(mine,m2),torch.maximum(th,th2))-6)/st).clamp(0,1))
    return out
def draw(A,B,f,g,s,o={},info=None,X3=None):
    o=dict(o); p={k:o.pop(k,d) for k,d in P0.items()}; i={}; O,C2=draw2.draw(A,B,f,g,s,o,i,X3); a,b=A[2],B[2]; H,W=a.shape[-2:]
    if info is not None: info.update(i)
    if p["still"]:      # nothing moves and A and B are equal within the noise: A's own pixels, gradually
        dc=(bx(a-b,9).abs()*torch.tensor([1.,.5,.5],device=dev)[:,None,None]).sum(0); q=(1-ss(3.,8.,bx(dc[None],9)[0]))*(1-ss(.4,1.5,2*i["v"].norm(dim=0))); q=bx(-Fn.max_pool2d(-q[None],5,1,2),5)[0]; qf=q.repeat_interleave(2,0).repeat_interleave(2,1); O=O*(1-qf)+A[0]*qf; C2=C2*(1-q)+A[1]*q
        if info is not None: info["still"]=q
    if not p["soft"]: return O,C2
    Y,X=torch.meshgrid(torch.arange(H,device=dev)+.5,torch.arange(W,device=dev)+.5,indexing="ij"); L=torch.cat([Fn.avg_pool2d(O[None,None],2)[0],C2]); fs=false_seams(L,a,b,i,s,X,Y,p["st"]); br=ss(p["b0"],p["b1"],bx(bx(fs[None],p["kb"]),9)[0]); br=bx(Fn.max_pool2d(br[None],p['dl'],1,p['dl']//2),9)[0]
    if 'filled' in i: br=br*(1-bx(Fn.max_pool2d(i['filled'][None],9,1,4),5)[0].clamp(0,1))
    if info is not None: info.update(broken=br,seams=fs)
    k=torch.tensor([1.,.5,.5],device=dev)[:,None,None]; acc=torch.zeros(3,H,W,device=dev); wt=torch.zeros(H,W,device=dev); C=[]; Q=[]
    for r in (0,)+tuple(p["rad"]):
        for dy,dx in ([(0,0)] if r==0 else N8):
            v=shift(i["v"],dy*r,dx*r); kn=shift(i["known"][None],dy*r,dx*r)[0]; va,vb=shift(i["va"][None],dy*r,dx*r)[0],shift(i["vb"][None],dy*r,dx*r)[0]; ax,ay,bx_,by=X-s*v[0],Y-s*v[1],X+(1-s)*v[0],Y+(1-s)*v[1]; q,q2=bil(a,ax,ay),bil(b,bx_,by); ia=((ax>0)&(ax<W)&(ay>0)&(ay<H)).float(); ib=((bx_>0)&(bx_<W)&(by>0)&(by<H)).float(); d=bx(((q-q2).abs()*k).sum(0,keepdim=True),5)[0]
            fit=torch.exp(-(d/p["tauf"])**2)*ia*ib; wa,wb=(1-s)*ia*(.02+va),s*ib*(.02+vb); w=(.05+kn)*(.05+fit)*(1. if r==0 else .8 if r==p["rad"][0] else .5); acc+=w*(q*wa+q2*wb)/(wa+wb+1e-6); wt+=w*((wa+wb)>1e-5); C.append((v,w)); Q.append((q*wa+q2*wb)/(wa+wb+1e-6))
    if p["pw"]:      # only here, inside a broken place: a motion counts the more, the more of the decisions around share it; an island bounded by false seams gives way to the thing around it
        tot=sum(w for _,w in C); N=[]
        for v,w in C: l=2+.1*v.norm(dim=0); N.append((v,w*(sum(w2*((v-u).norm(dim=0)<l) for u,w2 in C)/tot.clamp(min=1e-6))**p["pw"]))
        C=N; wt=sum(w for _,w in C); acc=sum(w*q for (_,w),q in zip(C,Q))
    S=acc/wt.clamp(min=1e-6); best=None      # one motion for the detail: the weighted median of those around
    for v,_ in C[:p['nc']]:
        l=2+.08*v.norm(dim=0); c=sum(w*((v-u).norm(dim=0)/l).clamp(max=1) for u,w in C)
        if best is None: best,bv=c,v
        else: g_=c<best-1e-4; best=torch.where(g_,c,best); bv=torch.where(g_[None],v,bv)
    if p["vm"]:      # vectors mixed instead of pictures (idea: Dense Inverse Search, Kroeger et al. 2016): only motions that lie close to the median one and in the same depth; weight 1/max(1, own error of this pixel); then the pixels of ONE frame
        lim=p["vl"]+.12*bv.norm(dim=0); num=torch.zeros(2,H,W,device=dev); den=torch.zeros(H,W,device=dev); bz_=None; a3,b3=bx(a,3),bx(b,3)
        for n,(v,w) in enumerate(C):
            r_=0 if n==0 else p["rad"][(n-1)//8]; dy,dx=(0,0) if n==0 else N8[(n-1)%8]; zz=shift(i["z"][None],dy*r_,dx*r_)[0]; near_=(1-(v-bv).norm(dim=0)/lim).clamp(min=0); e_=((bil(a3,X-s*v[0],Y-s*v[1])-bil(b3,X+(1-s)*v[0],Y+(1-s)*v[1])).abs()*k).sum(0); w_=near_/(e_/4).clamp(min=1.); num+=w_*v; den+=w_
        mv=torch.where(den>1e-3,num/den.clamp(min=1e-3),bv); mv=bx(mv,5)*.5+mv*.5 if p["vs"] else mv
        lab=lambda L_,x_,y_,sg:torch.exp(-((L_[:,y_.floor().long().clamp(0,H-1),x_.floor().long().clamp(0,W-1)]*sg-mv).norm(dim=0)/(4+.1*mv.norm(dim=0)))**2)
        sa=bx(lab(f[6][0],X-s*mv[0],Y-s*mv[1],1.)[None],9)[0]; sb=bx(lab(g[6][0],X+(1-s)*mv[0],Y+(1-s)*mv[1],-1.)[None],9)[0]; ax,ay,bx_,by=X-s*mv[0],Y-s*mv[1],X+(1-s)*mv[0],Y+(1-s)*mv[1]; ia=((ax>0)&(ax<W)&(ay>0)&(ay<H)); ib=((bx_>0)&(bx_<W)&(by>0)&(by<H)); useB=ib&((sb>sa+.35)|~ia)
        Yg,Xg=torch.meshgrid(torch.arange(H*2,device=dev),torch.arange(W*2,device=dev),indexing="ij"); m2=Fn.interpolate(mv[None],scale_factor=2,mode="bilinear",align_corners=False)[0]*2; uB=useB.repeat_interleave(2,0).repeat_interleave(2,1); t_=torch.where(uB,1-s,-s); yi,xi=(Yg+(t_*m2[1]).round()).long().clamp(0,H*2-1),(Xg+(t_*m2[0]).round()).long().clamp(0,W*2-1); one=torch.where(uB,B[0][yi,xi],A[0][yi,xi]); oc=torch.where(useB,bil(b,bx_,by)[1:],bil(a,ax,ay)[1:]); bf=Fn.interpolate(br[None,None],scale_factor=2,mode="bilinear",align_corners=False)[0,0]
        return O*(1-bf)+one*bf,C2*(1-br)+oc*br
    H2,W2=H*2,W*2; Yf,Xf=torch.meshgrid(torch.arange(H2,device=dev),torch.arange(W2,device=dev),indexing="ij"); up=lambda z:z.repeat_interleave(2,-2).repeat_interleave(2,-1); U=lambda q_:Fn.interpolate(q_[None,None],scale_factor=2,mode="bilinear",align_corners=False)[0,0]
    low=lambda z:bx(bx(z,p["lk"]),p["lk"]); det=A[0]-U(low(a)[0]); vf=up(bv)*2; D=det[(Yf-(s*vf[1]).round()).long().clamp(0,H2-1),(Xf-(s*vf[0]).round()).long().clamp(0,W2-1)]; So=U(low(S)[0])+D; bf=U(br)
    return O*(1-bf)+So*bf,C2*(1-br)+S[1:]*br

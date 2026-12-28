"""draw.py: the shown picture. Half-size mix of A and B by soft windows, full-size fine detail and grain of ONE frame moved in whole pixels.
1. landing: every block (4 half px) of A and of B is put into the cell where it lies at the shown moment; per cell the best of four kinds stays: A seen in both, B seen in both, A only, B only  (small scatter with atomic max, 260 000 blocks)
2. per half pixel: the 2 x 2 nearest cells x 4 kinds = 16 windows, each with samples of A and B; weight = window x evidence
3. per full pixel: strongest motion -> fine detail"""
import torch; from field import near,bil,N8; Fn=torch.nn.functional; dev="cuda"
P0=dict(slots=1,front=5.,tau=24.,alone=.3,wr=1.5,agree=3,floor=1e-5,kap=.03,q0=.4,cam=0)
def land(v,score,ok,sg,s,H,W):
    """cell -> number of the block that lands there with the highest score, or -1"""
    h,w=H//4,W//4; y,x=torch.meshgrid(torch.arange(h,device=dev)*4+2.,torch.arange(w,device=dev)*4+2.,indexing="ij"); p=s if sg>0 else s-1.; vv=v*sg; lx,ly=x+p*vv[0],y+p*vv[1]; cx,cy=(lx/4).floor().long(),(ly/4).floor().long(); g=ok&(cx>=0)&(cx<w)&(cy>=0)&(cy<h); n=torch.arange(h*w,device=dev).reshape(h,w)
    key=((score.clamp(0,1)*4095).long()<<20)|n; T=torch.full((h*w,),-1,device=dev,dtype=torch.long); T.scatter_reduce_(0,(cy*w+cx)[g],key[g],"amax"); T=T.reshape(h,w); return torch.where(T>=0,T&((1<<20)-1),T)
def box(z,k): return Fn.avg_pool2d(Fn.pad(z[None,None],(k//2,)*4,mode="replicate"),k,1)[0,0]
def draw(A,B,f,g,s,o={},info=None):
    """A,B = (Y full, UV, half YUV); f = (F filled, seen, hidden, known), g same for B"""
    o={**P0,**o}; a,b=A[2],B[2]; H,W=a.shape[-2:]; h,w=H//4,W//4; Y,X=torch.meshgrid(torch.arange(H,device=dev)+.5,torch.arange(W,device=dev)+.5,indexing="ij")
    F,sF,hF,kF,zF,oF,(LF,eF)=f; G,sG,hG,kG,zG,oG,(LG,eG)=g; E=[(F,sF,~hF,1.,0,zF),(G,sG,~hG,-1.,0,zG),(F,kF,hF,1.,1,zF),(G,kG,hG,-1.,2,zG)]
    acc=torch.zeros(3,H,W,device=dev); wt=torch.zeros(H,W,device=dev); bw=torch.zeros(H,W,device=dev); bv=torch.zeros(2,H,W,device=dev); bs=torch.zeros(H,W,device=dev); bk=torch.zeros(H,W,device=dev); br=torch.zeros(H,W,device=dev); wb2=torch.zeros(H,W,device=dev); wa2=torch.zeros(H,W,device=dev)
    x0,y0=(X/4-.5).floor(),(Y/4-.5).floor(); wt_=torch.tensor([1.,.5,.5],device=dev)[:,None,None]
    for D,sc,ok,sg,kind,z in E:
        T=land(D[:2],(.5+.25*(z if sg>0 else -z)+.25*sc) if kind==0 and o['slots'] else sc,ok,sg,s,H,W); V=D[:2].reshape(2,-1)*sg; Tv=torch.where(T[None]>=0,V[:,T.clamp(min=0)],0.); Tz=torch.where(T>=0,z.reshape(-1)[T.clamp(min=0)],0.); Tc=torch.where(T>=0,sc.reshape(-1)[T.clamp(min=0)],0.)
        for j in(0,1):
            for i in(0,1):
                cx,cy=x0+i,y0+j; ix,iy=cx.long().clamp(0,w-1),cy.long().clamp(0,h-1); c=Tc[iy,ix]
                v=Tv[:,iy,ix]; ax,ay=X-s*v[0],Y-s*v[1]; bx,by=X+(1-s)*v[0],Y+(1-s)*v[1]; r=torch.hypot(X/4-(cx+.5),Y/4-(cy+.5))/o["wr"]; win=(1-r).clamp(min=0)**2*(3-2*(1-r).clamp(0,1)); ia=((ax>0)&(ax<W)&(ay>0)&(ay<H)).float(); ib=((bx>0)&(bx<W)&(by>0)&(by<H)).float()
                p,q=bil(a,ax,ay),bil(b,bx,by); d=box(((p-q).abs()*wt_).sum(0),o["agree"]); ag=torch.exp(-(d/o["tau"])**2)
                fr=torch.exp(o['front']*Tz[iy,ix]); tol=1.5+.06*v.norm(dim=0); q_=lambda L_,x_,y_,sg_: torch.exp(-((L_[:,y_.floor().long().clamp(0,H-1),x_.floor().long().clamp(0,W-1)]*sg_-v).norm(dim=0)/tol)**2)
                # does the pixel of A, of B, really move like this window? (label per half pixel)
                va,vb=q_(LF,ax,ay,1.)*ia,q_(LG,bx,by,-1.)*ib; both=va*vb; e=fr*(both*(.1+.9*ag)+(1-both)*o['alone']*torch.maximum(va,vb)); qu=torch.maximum(va,vb); ma,mb=(1-s)*va+1e-4*ia,s*vb*(.05+.95*ag)+1e-4*ib
                ma,mb=torch.where(va>.5,ma,ma*.05),torch.where(vb>.5,mb,mb*.05)
                W_=win*(T[iy,ix]>=0)*(e+o['floor']); n=ma+mb+1e-6; acc+=W_*(p*ma+q*mb)/n; wt+=W_; wa2+=W_*qu; k=W_>bw; bw=torch.where(k,W_,bw); bv=torch.where(k[None],v,bv); bs=torch.where(k,(vb>2*va).float(),bs); bk=torch.where(k,torch.full_like(bs,float(kind+(3 if kind==0 and sg<0 else 0))),bk); br=torch.where(k,torch.where(both>.5,ag.clamp(min=.5),1.),br)
    L=acc/wt.clamp(min=1e-12); cf=wa2/wt.clamp(min=1e-12); L=calm(L,cf**2,o['kap']) if o['kap'] else L
    # full size: fine detail of one frame, moved by the strongest window's motion in whole pixels
    Yf,Xf=torch.meshgrid(torch.arange(H*2,device=dev),torch.arange(W*2,device=dev),indexing="ij"); up=lambda z:z.repeat_interleave(2,-2).repeat_interleave(2,-1); V=up(bv)*2; S=up(bs)>0; m=up(br.clamp(0,1)*(cf**2/(cf**2+o['kap']+1e-9))); ds=torch.where(S,1-s,-s); xf,yf=(Xf+(ds*V[0]).round()),(Yf+(ds*V[1]).round()); ins=(xf>=0)&(xf<W*2)&(yf>=0)&(yf<H*2); xi,yi=xf.long().clamp(0,W*2-1),yf.long().clamp(0,H*2-1)
    U=lambda z:Fn.interpolate(z[None,None],scale_factor=2,mode="bilinear",align_corners=False)[0,0]
    fine=lambda Z:Z[0]-U(Z[2][0]); fa,fb=fine(A),fine(B); D=torch.where(S,fb[yi,xi],fa[yi,xi])*ins; Lk=U(L[0]); O=Lk+m*D
    if info is not None: info.update(bw=bw,kind=bk,v=bv,src=bs,wt=wt,ag=br)
    return O,L[1:]
def calm(O,w,kap):
    """where nothing is known: a calm fill from the sure surroundings (pull-push pyramid)"""
    c=(w/(w+kap))[None]; P=[(O*c,c)]
    while min(P[-1][1].shape[-2:])>4: a,b=P[-1]; ph,pw=a.shape[-2]%2,a.shape[-1]%2; a,b=[Fn.pad(q[None],(0,pw,0,ph),mode="replicate")[0] for q in(a,b)]; g=Fn.avg_pool2d; a,b=g(a[None],2)[0]*4,g(b[None],2)[0]*4; P.append((a/b.clamp(min=1.),b/b.clamp(min=1.)))
    a,b=P[-1]; f=a/b.clamp(min=1e-6)
    for a,b in P[-2::-1]: u=Fn.interpolate(f[None],scale_factor=2,mode="bilinear",align_corners=False)[0][:,:a.shape[-2],:a.shape[-1]]; f=a+(1-b)*u
    return f

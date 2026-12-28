"""draw2.py: the shown picture in three steps, half size + fine detail in full size.
1. decide: per half pixel the best motion among the 16 windows that reach it (2 x 2 cells x 4 kinds). Evidence: does the pixel of A / of B really move like this (label maps), do A and B agree, who is in front
2. clean: vector median over the decisions; a pixel that is sure and in front keeps its own (thin things), a hole in something in front is closed
3. sample: A and B at that motion, mixed where both are the same thing; seams 1 px soft; fine detail and grain of ONE frame in whole pixels"""
import torch; from field import near,bil,N9,shift; from field import NCAND; from draw import land,box,calm; Fn=torch.nn.functional; dev="cuda"
P0=dict(tri=0,tb=40.,tg=16.,fill3=0,f3w=.04,f3r=28.,f3a=.7,f3q=.8,f3m=(40.,14.,14.),f3n=.3,f3z=-.1,way1=0,nolab=0,nrep=3,gt=.03,gr=24,twof=0,fk=9,fr=(6,14,28,45),ft=80.,fq=.5,lt=8.,dm=110.,fo=8.,fz=-.2,loose=0.,flat=10.,unproven=0.,third=0,ulim=.3,reach=(6,12,24,48,80),rim=2,nearest=0,coarse=1,tau=26.,alone=.3,wr=1.5,agree=1,front=5.,floor=1e-5,kap=.03,passes=(8,3,1),keep=6.,seam=1,ct=0.)
def draw(A,B,f,g,s,o={},info=None,X3=None):
    o={**P0,**o}; a,b=A[2],B[2]; H,W=a.shape[-2:]; h,w=H//4,W//4; Y,X=torch.meshgrid(torch.arange(H,device=dev)+.5,torch.arange(W,device=dev)+.5,indexing="ij")
    F,sF,hF,kF,zF,_,(LF,_)=f; G,sG,hG,kG,zG,_,(LG,_)=g; E=[(F,sF,~hF,1.,zF,1),(G,sG,~hG,-1.,zG,1),(F,kF,hF,1.,zF,0),(G,kG,hG,-1.,zG,0)]; wt_=torch.tensor([1.,.5,.5],device=dev)[:,None,None]
    def rim(V):      # pixels next to another motion hold a mixture of both things: no good as the only witness of what lies behind
        e=torch.zeros(H,W,device=dev); l=2+.08*V.norm(dim=0)
        for r_ in range(1,o["rim"]+1):
            for j,i in((0,r_),(r_,0),(0,-r_),(-r_,0)): e=torch.maximum(e,((shift(V,j,i)-V).norm(dim=0)>l).float())
        return e
    RA,RB=rim(LF),rim(LG); at=lambda M,x_,y_:M[y_.floor().long().clamp(0,H-1),x_.floor().long().clamp(0,W-1)]
    from field import soft3; a3,b3=soft3(a),soft3(b)
    def ev(v,loose=0.):
        ax,ay=X-s*v[0],Y-s*v[1]; bx,by=X+(1-s)*v[0],Y+(1-s)*v[1]; ia=((ax>0)&(ax<W)&(ay>0)&(ay<H)).float(); ib=((bx>0)&(bx<W)&(by>0)&(by<H)).float(); tol=1.5+.06*v.norm(dim=0)+loose
        q=lambda L_,x_,y_,sg_: torch.exp(-((L_[:,y_.floor().long().clamp(0,H-1),x_.floor().long().clamp(0,W-1)]*sg_-v).norm(dim=0)/tol)**2)
        p,r=bil(a,ax,ay),bil(b,bx,by); d=box(((p-r).abs()*wt_).sum(0),o["agree"]) if o['agree']>1 else ((bil(a3,ax,ay)-bil(b3,bx,by)).abs()*wt_).sum(0); va,vb=q(LF,ax,ay,1.)*ia,q(LG,bx,by,-1.)*ib; ka,kb=1-(1-vb)*at(RA,ax,ay)*.97,1-(1-va)*at(RB,bx,by)*.97; return p,r,va*ka,vb*kb,torch.exp(-(d/o["tau"])**2),ia,ib
    bw=torch.full((H,W),-1.,device=dev); bv=torch.zeros(2,H,W,device=dev); bz=torch.zeros(H,W,device=dev); bq=torch.zeros(H,W,device=dev); bf=bq.clone(); x0,y0=(X/4-.5).floor(),(Y/4-.5).floor()
    def plain(P): q_=P[0][None]; r_=Fn.max_pool2d(Fn.pad(q_[None],(2,)*4,mode="replicate"),8,4)[0,0]+Fn.max_pool2d(-Fn.pad(q_[None],(2,)*4,mode="replicate"),8,4)[0,0]; return torch.exp(-(r_[:h,:w]/o["flat"])**2)
    FL=(plain(a3),plain(b3))      # nothing to see in a block: its motion is not proven
    for D,sc,ok,sg,z,kind in E:
        T=land(D[:2],(.5+.25*(z if sg>0 else -z)+.25*sc) if kind else sc,ok,sg,s,H,W); n=T.clamp(min=0); V=D[:2].reshape(2,-1)*sg; Tv=V[:,n]; Tz=z.reshape(-1)[n]; Tf=FL[0 if sg>0 else 1].reshape(-1)[n]
        for j in(0,1):
            for i in(0,1):
                ix,iy=(x0+i).long().clamp(0,w-1),(y0+j).long().clamp(0,h-1); v=Tv[:,iy,ix]; zz=Tz[iy,ix]; _,_,va,vb,ag,ia,ib=ev(v,o['loose']*Tf[iy,ix]); r=torch.hypot(X/4-(x0+i+.5),Y/4-(y0+j+.5))/o["wr"]; win=((1-r).clamp(min=0)+.02); both=va*vb
                q=both*(.1+.9*ag)+(1-both)*o["alone"]*torch.maximum(va,vb); W_=win*(T[iy,ix]>=0)*(torch.exp(o["front"]*zz-o['unproven']*Tf[iy,ix]*(v.norm(dim=0)/32).clamp(max=1))*q+o["floor"]); k=W_>bw; bw=torch.where(k,W_,bw); bv=torch.where(k[None],v,bv); bz=torch.where(k,zz,bz); bq=torch.where(k,q,bq); bf=torch.where(k,Tf[iy,ix],bf)
    if info is not None: info["raw"]=bv.clone()
    for r in o["passes"]:
        lim=1.5+.08*bv.norm(dim=0); N=[(shift(bv,j*r,i*r),.1+shift(bq[None],j*r,i*r)[0]) for j,i in N9]; Zs=torch.cat([bz[None],bq[None]]); bc=None
        for (j,i),(c,_) in list(zip(N9,N))[:NCAND]:
            t=sum(wn*((c-n).norm(dim=0)/lim).clamp(max=1) for n,wn in N)
            if bc is None: bc=t-o["keep"]*bq*((bz+1)/2).clamp(0,1); nv,nz=bv,Zs
            else: k=t<bc-1e-3; bc=torch.where(k,t,bc); nv=torch.where(k[None],c,nv); nz=torch.where(k[None],shift(Zs,j*r,i*r),nz)
        bv,bz=nv,nz[0]; bq=torch.where((nv-N[0][0]).norm(dim=0)>.01,nz[1]*.7,nz[1])
    def beyond(v,w_,sg):
        # motion of the same thing in the pair next door: the measured one at its place if it fits, else the nearest fitting one around, else steady
        q_=s if sg>0 else s-1; px,py=X-q_*v[0],Y-q_*v[1]; st=-sg*v; lim=3+.3*v.norm(dim=0); out=st.clone(); got=torch.zeros(H,W,dtype=torch.bool,device=dev)
        for r_,j,i in [(0,0,0)]+[(r_,j,i) for r_ in(12,28,60,110) for j,i in N9[1:]]: m_=near(w_,px+i*r_,py+j*r_)[:2]; k=~got&((m_-st).norm(dim=0)<lim); out=torch.where(k[None],m_,out); got|=k
        return px+out[0],py+out[1],out
    def third(v,X_):
        # smallest difference between A and the frame before, or B and the frame after, along v
        d=torch.full((H,W),150.,device=dev); w4=torch.tensor([1.,.5,.5],device=dev)[:,None,None]
        for K_,KF,w_,sg,_ in X_: x3,y3,_o=beyond(v,w_,sg); q_=s if sg>0 else s-1; ins=(x3>0)&(x3<W)&(y3>0)&(y3<H); e_=((bil(a3 if sg>0 else b3,X-q_*v[0],Y-q_*v[1])-bil(K_,x3,y3)).abs()*w4).sum(0); e_=Fn.avg_pool2d(Fn.pad(e_[None,None],(4,)*4,mode="replicate"),9,1)[0,0]; d=torch.minimum(d,torch.where(ins,e_,150.))
        return d
    if o["twof"]:
        # REPAIR (rule from Carbon: a thing counts if BOTH frames show it): the shown pixel rests on one frame only, or contradicts itself, while a motion of the decisions around finds the same thing in A and in B here. Sharp, no mixing.
        w3=torch.tensor([1.,.5,.5],device=dev)[:,None,None]; b5=lambda z,k_:Fn.avg_pool2d(Fn.pad(z[None,None],(k_//2,)*4,mode="replicate"),k_,1)[0,0]
        at_=lambda L_,x_,y_:L_[:,y_.floor().long().clamp(0,H-1),x_.floor().long().clamp(0,W-1)]
        def fit(v): ax,ay=X-s*v[0],Y-s*v[1]; bx,by=X+(1-s)*v[0],Y+(1-s)*v[1]; ins=((ax>0)&(ax<W)&(ay>0)&(ay<H)&(bx>0)&(bx<W)&(by>0)&(by<H)).float(); P_,R_=bil(a3,ax,ay),bil(b3,bx,by); return b5(((P_-R_).abs()*w3).sum(0)*ins+150*(1-ins),o["fk"]),P_,R_
        for _ in range(o["nrep"]):
            p0,r0,va0,vb0,_,_,_=ev(bv); d0,_,_=fit(bv); one=torch.minimum(va0,vb0)<.5; shown=torch.where(vb0*.001>va0,bil(b3,X+(1-s)*bv[0],Y+(1-s)*bv[1]),bil(a3,X-s*bv[0],Y-s*bv[1])); bd=torch.full((H,W),1e9,device=dev); nv,nz=bv.clone(),bz.clone()
            # only near a false seam: a step between two motions many pixels apart that neither film frame has at its place
            sr=vb0*.001>va0; sg_=torch.where(sr,1-s,-s); at3=lambda dx,dy:torch.where(sr,bil(b3,X+sg_*bv[0]+dx,Y+sg_*bv[1]+dy),bil(a3,X+sg_*bv[0]+dx,Y+sg_*bv[1]+dy)); gs=torch.zeros(H,W,device=dev)
            for dy,dx in((0,1),(1,0)):
                n_=lambda z_:shift(z_,dy,dx); step=((n_(shown)-shown).abs()*w3).sum(0); m1=((at3(2*dx,2*dy)-shown).abs()*w3).sum(0); m2=((n_(shown)-n_(at3(-2*dx,-2*dy))).abs()*w3).sum(0); gs=torch.maximum(gs,((step-1.3*torch.maximum(m1,m2)-6)/18).clamp(0,1)*(2*(n_(bv)-bv).norm(dim=0)*max(s,1-s)>8))
            gate=(Fn.max_pool2d((b5(b5(gs,17),9)>o["gt"]).float()[None,None],2*o["gr"]+1,1,o["gr"])[0,0]>0) if o["gt"]>0 else torch.ones(H,W,dtype=torch.bool,device=dev)
            if o['tri'] and X3: t0_=third(bv,X3)
            for r_ in o["fr"]:
                for j,i in N9[1:]:
                    v=shift(bv,j*r_,i*r_); zz=shift(bz[None],j*r_,i*r_)[0]; dist=2*(v-bv).norm(dim=0)*max(s,1-s); d_,P_,R_=fit(v); lo,hi=torch.minimum(P_,R_),torch.maximum(P_,R_); out=((shown-hi).clamp(min=0)+(lo-shown).clamp(min=0)); out=b5((out*w3).sum(0),5)      # FlowInterExtra (MVTools) as a test: outside the range of what both frames show
                    la=(at_(LF,X-s*v[0],Y-s*v[1])-v).norm(dim=0); lb=(at_(LG,X+(1-s)*v[0],Y+(1-s)*v[1])+v).norm(dim=0); t1=o["lt"]+.05*v.norm(dim=0)
                    r1=(b5((la<t1).float(),5)>.6)&(b5((lb<t1).float(),5)>.6)&(zz>bz+.3)&(d_<o["dm"])&bool(o['way1'])      # both frames say: this pixel belongs to that thing, and it lies in front
                    r2=one&(d_<o["ft"])&(d_<o["fq"]*d0)&((torch.minimum(la,lb)<t1)|bool(o['nolab']))&(zz>bz-o["fz"])&(out>o["fo"])&gate      # shown by one frame only and badly matched; the other motion fits far better
                    r3=torch.zeros_like(r2)
                if o["tri"] and X3: r3=(t0_>o["tb"])&(third(v,X3)<o["tg"])&(torch.minimum(la,lb)<t1)&gate&(out>o["fo"])      # what is shown is confirmed by no third frame, the other motion is
                t=d_+.1*r_-40.*r1-200.*r3; k=(r1|r2|r3)&(dist>8)&(t<bd); bd=torch.where(k,t,bd); nv=torch.where(k[None],v,nv); nz=torch.where(k,zz,nz)
            ch=(bd<1e8).float(); ch=(b5(ch,7)>.5)&(bd<1e8)      # single pixels do not count
            bv=torch.where(ch[None],nv,bv); bz=torch.where(ch,nz,bz)
        if info is not None: info["repaired"]=ch.float()
    p,r,va,vb,ag,ia,ib=ev(bv,o['loose']*bf); third=None
    if X3 is not None and o["third"]:
        # places that neither A nor B shows: motion of what lies furthest behind around here, picture from the frame before A or after B
        kn0=torch.maximum(va,vb); u=kn0<o["ulim"]; bc=torch.full((H,W),1e9,device=dev); uv=bv.clone(); uq=torch.zeros(2,H,W,device=dev)
        for r_ in o["reach"]:
            for j,i in N9[1:]:
                t=shift(bz[None],j*r_,i*r_)[0]+.004*r_+(shift(kn0[None],j*r_,i*r_)[0]<.6)*1e3; k=t<bc; bc=torch.where(k,t,bc); uv=torch.where(k[None],shift(bv,j*r_,i*r_),uv); uq=torch.where(k[None],torch.stack([X+i*r_,Y+j*r_]),uq)
        best=torch.zeros(H,W,device=dev); col=torch.zeros(3,H,W,device=dev); src3=[]
        for K_,KF,w_,sg in X3:
            q=s if sg>0 else s-1; wv=near(w_,uq[0]-q*uv[0],uq[1]-q*uv[1])[:2]; base=uv*(-sg); wv=torch.where(((wv-base).norm(dim=0)<3+.25*uv.norm(dim=0))[None],wv,base); x3,y3=X-q*uv[0]+wv[0],Y-q*uv[1]+wv[1]; ins=((x3>0)&(x3<W)&(y3>0)&(y3<H)).float(); e3=(near(KF,x3,y3)[:2]+wv).norm(dim=0)/(2+.08*uv.norm(dim=0)); val=torch.exp(-e3**2)*ins; k=val>best+.1; best=torch.where(k,val,best); col=torch.where(k[None],bil(K_,x3,y3),col)
        # and A or B themselves with that motion, if they do show it
        _,_,va2,vb2,_,_,_=ev(uv); k=u&(torch.maximum(va2,vb2)>.5)&(bc<1e2); bv=torch.where(k[None],uv,bv); third=(u&~k&(best>.4)&(bc<1e2)).float()*best
        p,r,va,vb,ag,ia,ib=ev(bv)
    known=torch.maximum(va,vb); both=torch.minimum(va,vb)
    # ONE frame per place: the nearer one where both know the place, else the one that knows it
    pa,pb=(1-s if o["nearest"] else 1.)*va+1e-4*ia*(1+ag),(s if o["nearest"] else .001)*vb+1e-4*ib*ag; src=pb>pa; ds=torch.where(src,1-s,-s)*2; dx,dy=(ds*bv[0]).round(),(ds*bv[1]).round(); hx,hy=X+dx/2,Y+dy/2
    Sh=torch.where(src,bil(b,hx,hy),bil(a,hx,hy))
    # brightness between the two film frames: only the coarse difference (16 px), never the grain
    if o["coarse"]:
        t=torch.where(src,-(1-s),torch.full_like(ag,s)); w_=both*ag; D=Fn.avg_pool2d(((r-p)*t*w_)[None],8); Wd=Fn.avg_pool2d(w_[None,None],8); C=Fn.interpolate(D/(Wd+.05),scale_factor=8,mode="bilinear",align_corners=False)[0]; L=Sh+both*C[:,:H,:W]
    else: L=Sh
    e=torch.zeros(H,W,device=dev)
    for j,i in((0,1),(1,0),(0,-1),(-1,0)): e=torch.maximum(e,((shift(bv,j,i)-bv).norm(dim=0)>2).float())
    kn=(known+.15*ag)**2; m=kn/(kn+o["kap"])
    if third is not None: t3=box(third,3)*(third>0); L=L*(1-t3)+col*t3; kn=torch.maximum(kn*(1-t3),t3**2); m=m*(1-(third>0).float())
    if o["kap"]: L=calm(L,kn,o["kap"])
    m=box(box(m,3),3); L=Sh+(L-Sh)      # full-size pixels stay whole wherever the place is known; no second band is cut out, so nothing can ring at outlines
    up=lambda z:z.repeat_interleave(2,-2).repeat_interleave(2,-1); Yf,Xf=torch.meshgrid(torch.arange(H*2,device=dev),torch.arange(W*2,device=dev),indexing="ij"); xi,yi=(Xf+up(dx)).long().clamp(0,W*2-1),(Yf+up(dy)).long().clamp(0,H*2-1); full=torch.where(up(src),B[0][yi,xi],A[0][yi,xi])
    U=lambda z:Fn.interpolate(z[None,None],scale_factor=2,mode="bilinear",align_corners=False)[0,0]
    if info is not None: info.update(known=known,both=both,va=va,vb=vb,v=bv,kind=src.float()*2,bw=known,src=src,z=bz)
    # the full-size pixels of that frame, plus what the half-size picture changed
    M=U(m); O=M*full+U(L[0]-m*Sh[0]); O=torch.where(up(m)>.98,full+U((L[0]-Sh[0])*(m>.98)),O); C2=L[1:]
    if o["seam"]:      # stairs of the 2 px decisions: 3 x 3 mean, only on the seams, only as far as the step is one of the outline
        E=up(e); O=O*(1-.5*E)+.5*E*box(O,3)
    if o["fill3"] and X3:
        # A and B both hide this place, and what is decided there lies behind: real pixels of the frame before or after, along the background's motion
        from field import seen as seen_, soft3
        u=(1-known/.3).clamp(0,1)*(bz<o["f3z"])*(ag<.8); u=torch.maximum(u,((box(box((u>0).float(),13),9)>o['f3n'])&(bz<o['f3z'])).float()); done=torch.zeros(H,W,device=dev); F3=torch.zeros_like(O); c3=torch.zeros(2,H,W,device=dev); up2=lambda z_:z_.repeat_interleave(2,0).repeat_interleave(2,1)
        # what the sure background around looks like (lowest and highest value per colour, 128 half px wide): a filled pixel outside it is a piece of something else
        sm=((known>.7)&(bz<o["f3z"])&(e<.5)).float(); L0=torch.where((src)[None],bil(b3,hx,hy),bil(a3,hx,hy)); mp=lambda z_:Fn.interpolate(Fn.max_pool2d(Fn.max_pool2d(z_[None],8),17,1,8),size=(H,W),mode="bilinear",align_corners=False)[0]; hi_=mp(torch.where(sm[None]>0,L0,-1e4)); lo_=-mp(torch.where(sm[None]>0,-L0,-1e4)); mg=torch.tensor(o["f3m"],device=dev)[:,None,None]
        # one decision per opening (Carbon: coherent opening fill): which of the two frames shows a plausible background over the whole patch, not pixel by pixel
        um=(u>0).float(); wd=lambda z_:box(box(z_,33),33); qb=torch.full((H,W),o["f3q"],device=dev)
        for K_,KF,w_,sg,KY in X3:
            x3,y3,wv=beyond(bv,w_,sg); ins=((x3>1)&(x3<W-1)&(y3>1)&(y3<H-1)).float(); sk=near(seen_(KF,w_)[None],x3,y3)[0]; other_=((near(KF,x3,y3)[:2]+wv).norm(dim=0)>3+.12*bv.norm(dim=0)).float(); c_=bil(soft3(K_),x3,y3); val=ins*(1-sk*other_)*((c_<hi_+mg)&(c_>lo_-mg)).all(0)
            rm=sm*ins; dm=((c_-L0).abs()*torch.tensor([1.,.5,.5],device=dev)[:,None,None]).sum(0); ra=wd(rm*(dm<o["f3r"]))/wd(rm).clamp(min=1e-3); prf=(ra>o["f3a"])&(wd(rm)>o['f3w'])      # proof: on the sure background around the opening this frame shows the same as the picture
            q3=wd(val*um)/wd(um).clamp(min=1e-3)*prf; t_=(q3>qb)&(box(val,9)>.5)&(um>0); better=(q3>qb)&(um>0); qb=torch.where(better,q3,qb); done=torch.where(better,0.,done)
            pix=KY[(Yf+up2(((y3-Y)*2).round())).long().clamp(0,H*2-1),(Xf+up2(((x3-X)*2).round())).long().clamp(0,W*2-1)]; F3=torch.where(up2(t_),pix,F3); c3=torch.where(t_[None],bil(K_,x3,y3)[1:],c3); done=torch.where(t_,1.,done)
        w3_=box(done*(u>0),3)*(done>0); wf=up2(w3_); O=O*(1-wf)+F3*wf; C2=C2*(1-w3_)+c3*w3_
        if info is not None: info["filled"]=w3_
    return O,C2

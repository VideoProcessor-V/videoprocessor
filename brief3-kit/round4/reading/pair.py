"""pair.py: half pictures and fields of a run of film frames, kept on disk; shared by all trials"""
from data import *; import field as FD; Fn=torch.nn.functional
ARM=dict(b=('b',),c=('c',),d=('d',),d2=('d','nb,back,grid'),d3=('d','back,grid'),d15=('d',None,.15),d30=('d',None,.30))
TAGS=dict(a={},b=dict(lam=2.),c=dict(lam=2.,pnew=.2),d=dict(lam=5.,pnew=.15),e=dict(lam=5.,pnew=.15),lean={},lean2={},lean3={},lean4={},leanf={},movf={},movxf={},w=dict(lam=5.,pnew=.15,wide=(8,13,22,36)),f=dict(lam=3.,pnew=.15))
def half(Y,UV): return torch.cat([Fn.avg_pool2d(Y[None,None],2)[0],UV])
class Run:
    def __init__(s,key,tag="a"):
        s.key,s.c,s.tag=key,C[key[0]],tag; s.sp=s.c["spacing"]; s.fr={}; s.fd={}; (s.lo,s.hi),s.pairs=SPAN[key]
    def frame(s,k):
        if k not in s.fr:
            if len(s.fr)>5: s.fr.pop(next(iter(s.fr)))
            Y,UV=planes(s.c,s.key[1]+k*s.sp); s.fr[k]=(Y,UV,half(Y,UV))
        return s.fr[k]
    def truth(s,k,j): return planes(s.c,s.key[1]+k*s.sp+j)
    def raw(s,k):
        """(F,G) of the pair k -> k+1; None outside"""
        if not s.lo<=k<s.hi: return None
        if k not in s.fd:
            p=HERE+r"\nv\f_%s%s_%s_%d_%d.pt"%("" if SV=="nv" else SV+"_",s.tag,*s.key,k)
            if os.path.exists(p) and not s.tag.startswith('arm'): s.fd[k]=tuple(q.to(dev).float() for q in torch.load(p))
            else:
                if s.tag.startswith("arm"):
                    f,g=[q/2 for q in start(s.key,k)]; I,J=s.frame(k)[2],s.frame(k+1)[2]; e=s.raw(k-1); ef=eg=None; y_,x_=torch.meshgrid(torch.arange(270,device=dev)*4+2.,torch.arange(480,device=dev)*4+2.,indexing="ij")
                    if e is not None: ef=-e[1][:2]; q=FD.near(g,x_/2,y_/2)[:2]; eg=FD.near(e[1],x_+q[0],y_+q[1])[:2]
                    r=FD.arms(I,J,f,g,ef,eg,bool((k-s.lo)&1),*ARM[s.tag[3:]]); s.ch=getattr(s,"ch",{}); s.ch[k]=r[2]; s.fd[k]=r[:2]; return r[:2]
                if s.tag.startswith("mov"):      # owner's moved grid: half a block further in every other pair, result of the pair before carried along as one more guess (movxf: carried along only)
                    f,g=[q/2 for q in start(s.key,k)]; I,J=s.frame(k)[2],s.frame(k+1)[2]; e=s.raw(k-1); y_,x_=torch.meshgrid(torch.arange(270,device=dev)*4+2.,torch.arange(480,device=dev)*4+2.,indexing="ij"); ef=eg=None
                    if e is not None: ef=-e[1][:2]; q=FD.near(g,x_/2,y_/2)[:2]; eg=FD.near(e[1],x_+q[0],y_+q[1])[:2]
                    off=bool((k-s.lo)&1) and s.tag=="movf"; r=(FD.moved(I,J,f,g,ef,off),FD.moved(J,I,g,f,eg,off)); torch.save(tuple(q_.cpu() for q_ in r),p); s.fd[k]=r; return r
                f,g=[q/2 for q in start(s.key,k)]; I,J=s.frame(k)[2],s.frame(k+1)[2]; S=FD.lean if s.tag.startswith('lean') else FD.search; f2,g2=second(s.key,k); r=(S(I,J,f,g,f2,g2,**TAGS[s.tag]),S(J,I,g,f,g2,f2,**TAGS[s.tag])); torch.save(tuple(q.cpu() for q in r),p); s.fd[k]=r
        return s.fd[k]
    def extra(s,k):
        r=[]
        if k-1>=s.lo: r.append((s.frame(k-1)[2],s.raw(k-1)[0],s.raw(k-1)[1],1,s.frame(k-1)[0]))
        if k+2<=s.hi: r.append((s.frame(k+2)[2],s.raw(k+1)[1],s.raw(k+1)[0],-1,s.frame(k+2)[0]))
        return r
    def full(s,k): return products(s.raw(k-1),s.raw(k),s.raw(k+1),s.frame(k-1)[2] if k-1>=s.lo else None,s.frame(k)[2],s.frame(k+1)[2],s.frame(k+2)[2] if k+2<=s.hi else None)
def products(P,M,N,Kp,I,J,Kn):
    """P, M, N: raw fields (forward, backward) of the pair before, this one, the one after (None = not there); Kp, I, J, Kn: half pictures before, A, B, after.
    returns per direction: F (filled), seen, hidden, known, front, (label per half pixel, its cost)"""
    F,G=M; sF,sG=FD.seen(F,G),FD.seen(G,F); L=[]
    if os.environ.get("DOUBT","1")=="1":
        d=[torch.zeros_like(sF,dtype=torch.bool)]*2; F0,G0=F,G
        if P: F,d[0]=FD.doubt(F0,sF,P[1],FD.seen(P[1],P[0]))
        if N: G,d[1]=FD.doubt(G0,sG,N[0],FD.seen(N[0],N[1]))
        sF,sG=FD.seen(F,G)*~d[0],FD.seen(G,F)*~d[1]
    for X,sX,Q,I_ in((F,sF,P and (P[1],P[0]),I),(G,sG,N and (N[0],N[1]),J)): a=(Q[0],FD.seen(*Q)) if Q else (None,None); L.append(FD.fill(X,sX,*a,I_))
    (sF,hF,_),(sG,hG,_)=FD.again(I,J,L[0][0],L[1][0],L[0][1],L[1][1],sF,sG); out=[]
    for (v,_,kn,want,ok),sX,hid,O,sO,Q,I_,K_ in((L[0],sF,hF,L[1][0],sG,P,I,Kp),(L[1],sG,hG,L[0][0],sF,N,J,Kn)):
        sure=torch.zeros_like(sX)
        if Q:
            Hh,Wh=I_.shape[-2:]; Y_,X_=torch.meshgrid(torch.arange(Hh,device=dev)+.5,torch.arange(Wh,device=dev)+.5,indexing="ij"); w=FD.near(want,X_,Y_); x,y=X_-w[0],Y_-w[1]; ins=(x>0)&(x<Wh)&(y>0)&(y<Hh); d=((I_-FD.bil(K_,x,y)).abs()*torch.tensor([1.,.5,.5],device=dev)[:,None,None]).sum(0); d=Fn.avg_pool2d(d[None,None],3,1,1)[0,0]; sure=Fn.avg_pool2d((torch.exp(-(d/25)**2)*ins)[None,None],4)[0,0]*ok
        Z,sf=FD.votes(v,hid.float(),sure,O,sO); out.append([v,sX,hid,kn,Z,sf])
    (Za,Zb),(va,vb)=(out[0][4],out[1][4]),(out[0][0],out[1][0]); za,zb=FD.other(va,vb,Za,Zb),FD.other(vb,va,Zb,Za); out[0][4]=FD.spread(va,za,out[0][5]); out[1][4]=FD.spread(vb,zb,out[1][5]); R=[]
    for o,l,I_,J_,K_,Q in((out[0],L[0],I,J,Kp,P),(out[1],L[1],J,I,Kn,N)):
        v,u=FD.refill(o[0],o[2],l[4],o[4],o[1],I_); z=torch.where(u,o[4].clamp(max=-.3),o[4]); L1=os.environ.get("LAB","1"); lb,e=(FD.labels if L1=="5" else FD.labels1)(I_,J_,K_ if Q else None,v,l[3],l[4],**(dict(cross=True) if L1=="x" else {})); R.append([v,o[1],o[2],o[3],z,None,(FD.clean(lb,I_,tuple(map(int,os.environ.get("LCP","2").split(",")))),e)])
    return R
def vecpic(I,v,mark,box):
    """hue = direction, light = length; hidden places darker"""
    x,y=box; a=torch.atan2(v[1],v[0]); l=v.norm(dim=0); hsv=torch.stack([(a/6.2832%1)*179,torch.full_like(a,220),(60+l.clamp(max=250)**.5*12).clamp(max=255)],-1).byte().cpu().numpy(); q=cv2.cvtColor(hsv,cv2.COLOR_HSV2BGR); q[mark.cpu().numpy()]=(q[mark.cpu().numpy()]*.45).astype(np.uint8); q=np.repeat(np.repeat(q,8,0),8,1)[y:y+CH,x:x+CW]; return (.6*q+.4*I).astype(np.uint8)

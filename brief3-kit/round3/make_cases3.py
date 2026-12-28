"""draws cases2: a rider-like figure (coat, sleeve, trousers with letters, face, boot) of several shades; exact truth; vectors as a block matcher gives them (the motion that covers most of the structure in a block, small errors)"""
import numpy as np, sys
K=r"C:\dev\gemini-handoff\motion-sweep\kit\cases3"; H,W=384,640; SS=3
rng=np.random.default_rng(27)
def field(seed,cell,amp,h=900,w=1500):
    r=np.random.default_rng(seed); g=r.normal(size=(h//cell+3,w//cell+3)); y=np.arange(h)/cell; x=np.arange(w)/cell; j,i=y.astype(int),x.astype(int); a,b=(y-j)[:,None],(x-i)[None]; a,b=a*a*(3-2*a),b*b*(3-2*b)
    return amp*((1-a)*((1-b)*g[j][:,i]+b*g[j][:,i+1])+a*((1-b)*g[j+1][:,i]+b*g[j+1][:,i+1]))
def smp(T,x,y):
    x,y=np.clip(x,0,T.shape[1]-1.01),np.clip(y,0,T.shape[0]-1.01); i,j=x.astype(int),y.astype(int); a,b=x-i,y-j; return (1-b)*((1-a)*T[j,i]+a*T[j,i+1])+b*((1-a)*T[j+1,i]+a*T[j+1,i+1])
def cap(x,y,x0,y0,x1,y1,r0,r1):
    dx,dy=x1-x0,y1-y0; t=np.clip(((x-x0)*dx+(y-y0)*dy)/(dx*dx+dy*dy),0,1); return np.hypot(x-x0-t*dx,y-y0-t*dy)<r0+t*(r1-r0)
def figure(x,y,lo,hi,mid,sw):
    """parts in figure coordinates, later ones in front; sw = swing of arm and leg in px"""
    P=[(cap(x,y,-30,70,-55+sw,150,17,12),mid*.8),(cap(x,y,-20,-20,60,30,42,46),lo),(cap(x,y,60,40,10,95,30,24),hi),(cap(x,y,10,95,45,150,20,14),hi*.97),(cap(x,y,45,150,55,185,15,13),lo*.85),
       (np.hypot((x+70)/24,(y+48)/28)<1,mid),((np.hypot((x+66)/30,(y+64)/24)<1)&(y<-55),hi*.95),(cap(x,y,-25,-15,-55-sw*.4,45,16,12),hi*.92),(cap(x,y,-55-sw*.4,45,-75-sw*.4,70,11,9),mid*.7)]
    return P

def busy(seed,amp):
    r=np.random.default_rng(seed); T=field(seed,30,amp*.6)+field(seed+1,7,amp*.5)+field(seed+2,3,amp*.25)
    for _ in range(26): y=int(r.integers(0,880)); x=int(r.integers(0,1450)); T[y:y+int(r.integers(3,9)),x:x+int(r.integers(60,260))]+=amp*r.choice([-1.6,1.9])
    for _ in range(18): x=int(r.integers(0,1480)); T[:,x:x+int(r.integers(4,22))]+=amp*r.choice([-1.2,1.4])
    return T
def smear(T,n):
    if n<2: return T
    c=np.cumsum(np.pad(T,((0,0),(n,0)),mode="edge"),1); return (c[:,n:]-c[:,:-n])/n
def case3(name,vb,figs,base,amp,blur=9,wrong=.12,tex=1.,shifts=(.4,.8),lost=.15):
    """figs: list of (x0,y0,(vx,vy),lo,hi,mid,swing,scale), later ones in front. wrong = share of an object's blocks that carry the background's motion or are 4 to 10 px off, as on film"""
    T1=smear(busy(41,amp),blur); C1=(field(8,14,16)+field(9,4,9))*tex
    def pic(s):
        yy,xx=np.mgrid[0:H*SS,0:W*SS]; x,y=(xx+.5)/SS,(yy+.5)/SS; O=base+smp(T1,x-vb[0]*s+400,y-vb[1]*s+250); L=np.zeros(O.shape,np.int16)
        for n,(x0,y0,v,lo,hi,mid,sw,sc) in enumerate(figs):
            fx,fy=(x-x0-v[0]*s)/sc,(y-y0-v[1]*s)/sc; t=smp(C1,np.clip(fx+500+n*90,0,1490),np.clip(fy+400,0,890))
            for k,(m,val) in enumerate(figure(fx,fy,lo,hi,mid,sw*(s-.5)),1): O=np.where(m,val+t,O); L=np.where(m,k+16*n,L)
        q=lambda Z:Z.reshape(H,SS,W,SS).mean((1,3)); return q(np.clip(O,64,960)),L[SS//2::SS,SS//2::SS]
    A,La=pic(0.); B,Lb=pic(1.); T=[pic(s) for s in shifts]
    def vec(I,L,sg):
        gy,gx=np.gradient(I); G=np.hypot(gx,gy)+1.; o=np.zeros((H//16,W//16,4),np.float32); o[...,2]=1
        for j in range(H//16):
            for i in range(W//16):
                c=np.s_[j*16:j*16+16,i*16:i*16+16]; f=(L[c]>0)*G[c]; F=f.sum()>.5*G[c].sum(); p=L[c][L[c]>0]; v=np.array(vb,float)
                if F:
                    k=np.bincount(p).argmax(); n,k=(k-1)//16,(k-1)%16+1; v=np.array(figs[n][2],float); sw=figs[n][6]
                    if k==1: v[0]+=sw*.6
                    if k in(8,9): v[0]-=sw*.25
                    u=rng.random()
                    if u<wrong/2: v=np.array(vb,float)
                    elif u<wrong: v+=rng.uniform(4,10)*np.array([np.cos(q:=rng.uniform(0,6.28)),np.sin(q)])
                o[j,i,:2]=sg*v+rng.normal(0,.3,2)
                if (0<(L[c]>0).mean()<1) and rng.random()<lost: o[j,i,2]=0
        return o
    u=lambda q:np.clip(np.rint(q),0,1023).astype(np.uint16); np.savez_compressed(K+"\\"+name,A=u(A),B=u(B),fwd=vec(A,La,1),bwd=vec(B,Lb,-1),shifts=np.array(shifts),truth=np.stack([u(t[0]) for t in T]),mask=np.stack([(t[1]>0)*(t[1]) for t in T]).astype(np.uint8),up=False); print(name,A.min(),A.max(),flush=True)
import os; os.makedirs(K,exist_ok=True)
W1=(730,860,560)
case3("shirt_light_busy",(54,0),[(320,185,(3,2),*W1,8,1.)],470,110,tex=.25)
case3("shirt_light_wrongvec",(54,0),[(320,185,(3,2),*W1,8,1.)],470,110,tex=.25,wrong=.3)
case3("two_riders_same",(48,0),[(400,175,(-6,1),*W1,6,.95),(270,195,(3,2),700,840,540,8,1.)],450,110,tex=.3)
case3("rider_at_edge",(50,0),[(40,185,(4,1),250,780,480,10,1.),(610,200,(-5,2),230,420,300,10,1.)],420,110,tex=.6)
case3("dark_on_dark",(50,0),[(320,185,(-4,2),200,270,235,12,1.)],240,34,tex=.5)

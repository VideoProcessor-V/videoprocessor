"""draws cases2: a rider-like figure (coat, sleeve, trousers with letters, face, boot) of several shades; exact truth; vectors as a block matcher gives them (the motion that covers most of the structure in a block, small errors)"""
import numpy as np, sys
K=r"C:\dev\gemini-handoff\motion-sweep\kit\cases2"; H,W=384,640; SS=3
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
def case(name,vb,vf,bg,lo,hi,mid,grain=0.,zoom=0.,sw=0.,blur=0,shifts=(.4,.8)):
    base,amp=bg; T1=field(5,46,amp)+field(6,17,amp*.7)+field(7,5,amp*.35); 
    if blur: c=np.cumsum(np.pad(T1,((0,0),(blur,0)),mode="edge"),1); T1=(c[:,blur:]-c[:,:-blur])/blur
    C1=field(8,14,16)+field(9,4,9); Gb,Gf=rng.normal(size=T1.shape),rng.normal(size=T1.shape)
    def pic(s,both=False):
        yy,xx=np.mgrid[0:H*SS,0:W*SS]; x,y=(xx+.5)/SS,(yy+.5)/SS; z=1+zoom*s; bx=(x-W/2)/z+W/2-vb[0]*s; by=(y-H/2)/z+H/2-vb[1]*s
        O=base+smp(T1,bx+400,by+250); L=np.zeros(O.shape,np.int16); fx,fy=x-330-vf[0]*s,y-185-vf[1]*s; tex=smp(C1,fx+500,fy+400)
        for k,(m,v) in enumerate(figure(fx,fy,lo,hi,mid,sw*(s-.5)),1): O=np.where(m,v+tex,O); L=np.where(m,k,L)
        let=(np.abs((fx-35+(fy-70)*.9))<9)&(fy>45)&(fy<92)&(((fy-45)//8).astype(int)%2==0)&(L==3); O=np.where(let,lo*.8,O)
        if grain: O=O+grain*np.where(L>0,smp(Gf,fx+500,fy+400),smp(Gb,bx+400,by+250)) if not both else O
        q=lambda Z:Z.reshape(H,SS,W,SS).mean((1,3)); return q(O),L[SS//2::SS,SS//2::SS]
    A,La=pic(0.); B,Lb=pic(1.); T=[pic(s) for s in shifts]
    def vec(I,L,sg):
        gy,gx=np.gradient(I); G=np.hypot(gx,gy)+1.; o=np.zeros((H//16,W//16,4),np.float32); o[...,2]=1
        yy,xx=np.mgrid[0:H,0:W]+.5; 
        for j in range(H//16):
            for i in range(W//16):
                c=np.s_[j*16:j*16+16,i*16:i*16+16]; f=(L[c]>0)*G[c]; F=f.sum()>.5*G[c].sum(); p=L[c][L[c]>0]
                if F:
                    k=np.bincount(p).argmax(); v=np.array(vf,float)
                    if k in(1,): v[0]+=sw*.6
                    if k in(8,9): v[0]-=sw*.25
                else: v=np.array([vb[0]+zoom*(xx[c].mean()-W/2),vb[1]+zoom*(yy[c].mean()-H/2)],float)
                o[j,i,:2]=sg*v+rng.normal(0,.25,2)
                if (0<(L[c]>0).mean()<1) and rng.random()<.25: o[j,i,2]=0
        return o
    u=lambda q:np.clip(np.rint(q),0,1023).astype(np.uint16); np.savez_compressed(K+"\\"+name,A=u(A),B=u(B),fwd=vec(A,La,1),bwd=vec(B,Lb,-1),shifts=np.array(shifts),truth=np.stack([u(t[0]) for t in T]),mask=np.stack([t[1] for t in T]).astype(np.uint8),up=False); print(name,A.min(),A.max(),flush=True)
case("rider_pan",(46,0),(4,2),(330,55),230,760,480,blur=9)
case("rider_same_dark",(38,0),(-3,1),(255,45),225,420,300)
case("rider_same_light",(-30,3),(8,0),(690,45),640,820,560,grain=10)
case("rider_grain",(30,0),(2,3),(330,50),230,760,480,grain=34)
case("rider_zoom",(0,0),(3,0),(330,60),230,760,480,zoom=.07)
case("rider_limbs",(24,0),(4,0),(330,50),230,760,480,sw=22)

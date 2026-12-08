import ctypes as c, socket, subprocess, time, os, sys
import numpy as np
from PIL import Image
# usage: python3 vnc_shots.py LIBRFB.so OUTDIR   (needs Xvnc, xterm, xclock, xeyes, xsetroot)
HERE=os.path.dirname(os.path.abspath(__file__))+'/'
LIB=sys.argv[1]; OUT=sys.argv[2].rstrip('/')+'/'
DISP=':198'; PORT=5978
srv=subprocess.Popen(['Xvnc',DISP,'-rfbport',str(PORT),'-SecurityTypes','None','-geometry','1280x720','-depth','24','-nolisten','tcp'],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
procs=[srv]
import atexit
atexit.register(lambda: [p.kill() for p in procs])
time.sleep(1.5)
env=dict(os.environ,DISPLAY=DISP)
subprocess.run(['xsetroot','-solid','#2b4c6f'],env=env)
procs.append(subprocess.Popen(['xterm','-geometry','62x14+4+4','-fa','DejaVu Sans Mono','-fs','8','-bg','#101418','-fg','#d0d0d0','-e',HERE+'fake_shell.sh'],env=env))
procs.append(subprocess.Popen(['xclock','-geometry','150x150+470+30','-update','1'],env=env))
procs.append(subprocess.Popen(['xeyes','-geometry','120x90+640+60'],env=env))
time.sleep(2)
lib=c.CDLL(os.path.abspath(LIB))
RECV=c.CFUNCTYPE(c.c_int,c.c_void_p,c.c_void_p,c.c_size_t,c.c_int)
SEND=c.CFUNCTYPE(c.c_bool,c.c_void_p,c.c_void_p,c.c_size_t)
PRES=c.CFUNCTYPE(None,c.c_void_p,c.c_uint,c.c_uint,c.c_uint,c.c_uint,c.POINTER(c.c_uint16))
KEY=c.CFUNCTYPE(c.c_int,c.c_void_p)
ENC=c.CFUNCTYPE(None,c.c_char_p,c.c_void_p)
LBL=c.CFUNCTYPE(None,c.c_void_p,c.c_char_p)
NOW=c.CFUNCTYPE(c.c_int64,c.c_void_p)
class IO(c.Structure):
    _fields_=[('recv',RECV),('send',SEND),('draw',PRES),('key',KEY),('encrypt',ENC),('ctx',c.c_void_p),('encodings',c.c_uint),('label',LBL),('mode',c.POINTER(c.c_uint)),('now_ms',NOW),('subpixel',c.POINTER(c.c_uint)),('subpixel_chosen',c.CFUNCTYPE(None,c.c_void_p,c.c_uint)),('mouse_mode',c.CFUNCTYPE(None,c.c_void_p,c.c_bool))]
lib.rfb_view.argtypes=[c.POINTER(IO),c.c_char_p]; lib.rfb_view.restype=c.c_char_p
FN=0x10000
# script: (key or None, name to save after settling)
script=[(None,'vnc_1x1'),(FN|ord('z'),'vnc_2x1')]
s=socket.create_connection(('127.0.0.1',PORT))
fb=bytearray(240*135*2); st={'idle':0,'step':0,'pending':None,'t':time.time()}
@RECV
def recv(ctx,p,n,t):
    s.settimeout(t/1000)
    try: d=s.recv(n)
    except socket.timeout: st['idle']+=1; return 0
    if not d: return -1
    st['idle']=0; c.memmove(p,d,len(d)); return len(d)
@SEND
def send(ctx,p,n): s.sendall(c.string_at(p,n)); return True
@PRES
def pres(ctx,x,y,w,h,px):
    b=c.string_at(px,w*h*2)
    for j in range(h): fb[((y+j)*240+x)*2:((y+j)*240+x+w)*2]=b[j*w*2:(j+1)*w*2]
def save(name):
    v=np.frombuffer(bytes(fb),dtype='>u2').reshape(135,240).astype(np.uint32)
    rgb=np.stack([(v>>11)<<3,((v>>5)&63)<<2,(v&31)<<3],-1).astype(np.uint8)
    Image.fromarray(rgb).resize((720,405),Image.NEAREST).save(OUT+name+'.png'); print('saved',name)
@KEY
def key(ctx):
    if st['idle']<15 : return 0
    if st['step']>=len(script): return -1
    k,name=script[st['step']]
    if st['pending']:
        save(st['pending']); st['pending']=None; st['step']+=1; st['idle']=0; return 0
    st['pending']=name; st['idle']=0
    return k or 0
mode=c.c_uint(0); sub=c.c_uint(0)
io=IO(recv=recv,send=send,draw=pres,key=key,encrypt=ENC(),ctx=None,encodings=6,label=LBL(lambda a,b:None),mode=c.pointer(mode),now_ms=NOW(lambda ctx:int(time.time()*1000)),subpixel=c.pointer(sub),subpixel_chosen=c.CFUNCTYPE(None,c.c_void_p,c.c_uint)(),mouse_mode=c.CFUNCTYPE(None,c.c_void_p,c.c_bool)())
print(lib.rfb_view(c.byref(io),b''))

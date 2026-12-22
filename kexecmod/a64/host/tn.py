# tn.py TIMEOUT 'cmd' ... : run commands ('-' = from stdin) in the initramfs telnet shell
import socket,sys,time
s=socket.create_connection(('192.168.1.191',23),5); s.settimeout(.3); b=b''
def rx():
    global b
    try: d=s.recv(65536)
    except socket.timeout: return
    if not d: raise SystemExit(b.decode(errors='replace')+'\n[closed]')
    o=b'';i=0
    while i<len(d):
        if d[i]==255 and i+2<len(d):
            c,opt=d[i+1],d[i+2]
            if c==253: s.sendall(bytes([255,252,opt]))
            elif c==251: s.sendall(bytes([255,254,opt]))
            i+=3
        else: o+=d[i:i+1]; i+=1
    b+=o
t=time.time()+4
while b'# ' not in b and time.time()<t: rx()
s.sendall(b'stty -echo 2>/dev/null; PS1=\n'); time.sleep(.3); rx(); b=b''
for c in sys.argv[2:]: s.sendall((sys.stdin.read() if c=='-' else c).encode()+b'\n')
s.sendall(b'echo EN""D\n'); t=time.time()+float(sys.argv[1])
while b'END' not in b.replace(b'EN""D',b'') and time.time()<t: rx()
print(b.decode(errors='replace').replace('\r',''))

#!/usr/bin/env python3
"""Build the native DNS endpoint and exercise its real Unix wire protocol."""
import array,os,pathlib,socket,struct,subprocess,tempfile,time
root=pathlib.Path(__file__).resolve().parents[2]
build=tempfile.TemporaryDirectory(prefix='idroid-dns-build-')
program=build.name+'/dns-proxy'
subprocess.run([os.environ.get('CC','cc'),'-std=c11','-O2','-Wall','-Wextra','-Werror',str(root/'tools/dns-proxy.c'),'-o',program],check=True)
context=b'client01'
def header(op,payload=b'',ctx=context,flags=0,version=1):return struct.pack('!IIII',version,len(payload),flags,op)+ctx+struct.pack('!I',0)+payload
def exact(s,n):
 b=b''
 while len(b)<n:
  p=s.recv(n-len(b))
  if not p:raise EOFError((len(b),n))
  b+=p
 return b
def ack(s):return struct.unpack('!i',exact(s,4))[0]
def reply(s):
 h=exact(s,28);version,n,flags,op=struct.unpack_from('!IIII',h);assert version==1 and h[16:24]==context
 p=exact(s,n);fl,idx,error=struct.unpack_from('!IIi',p);return h,op,fl,error,p
with tempfile.TemporaryDirectory(prefix='idroid-dns-') as d:
 path=d+'/dns';p=subprocess.Popen([program,path],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
 try:
  assert b'listening on' in p.stderr.readline()
  def connect():
   s=socket.socket(socket.AF_UNIX);s.settimeout(15);s.connect(path);return s
  def query(protocol=1,shared=False,op=15):
   s=connect()
   if shared:
    s.sendall(header(1));assert ack(s)==0
   payload=struct.pack('!III',0,0,protocol)+b'localhost\0' if op==15 else struct.pack('!II',0,0)+b'localhost\0'+struct.pack('!HH',1,1)
   if shared:
    r,w=socket.socketpair();data=header(op,b'\0'+payload);s.sendall(data[:-1]);s.sendmsg([data[-1:]],[ (socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array('i',[w.fileno()])) ]);w.close();assert ack(r)==0;r.close()
   else:s.sendall(header(op,payload));assert ack(s)==0
   answers=[]
   while True:
    h,replyop,flags,error,payload=reply(s);assert replyop==(72 if op==15 else 68)
    nameend=payload.index(0,12);rrtype,rrclass,n=struct.unpack_from('!HHH',payload,nameend+1);data=payload[nameend+7:nameend+7+n];ttl=struct.unpack_from('!I',payload,nameend+7+n)[0]
    assert ttl==0 and rrclass==1
    if not error:
     assert data in [socket.inet_pton(socket.AF_INET,'127.0.0.1'),socket.inet_pton(socket.AF_INET6,'::1')]
     answers.append(rrtype)
    if not flags&1:break
   assert answers
   s.close();return answers
  assert query()==[1]
  assert 28 in query(2)
  assert set(query(3))=={1,28}
  assert query(shared=True)==[1]
  assert query(op=8)==[1]
  # Malformed messages, explicit unsupported replies, and header bounds.
  for op,payload,expected in [(15,b'\0'*12,-65540),(15,struct.pack('!III',0,0,8)+b'localhost\0',-65544),(8,struct.pack('!II',0,0)+b'localhost\0'+struct.pack('!HH',64,1),-65544),(77,b'',-65544)]:
   with connect() as s:s.sendall(header(op,payload));assert ack(s)==expected
  with connect() as s:
   s.sendall(header(77,flags=4));h,op,flags,error,payload=reply(s);assert op==73 and error==-65544
  with connect() as s:s.sendall(struct.pack('!IIII',1,65537,0,15)+context+b'\0'*4);assert s.recv(1)==b''
  with connect() as s:s.sendall(header(15,version=2));assert s.recv(1)==b''
  # Existing regular files and live sockets are not overwritten.
  regular=d+'/file';pathlib.Path(regular).write_text('sentinel')
  q=subprocess.run([program,regular],capture_output=True);assert q.returncode and pathlib.Path(regular).read_text()=='sentinel'
  q=subprocess.run([program,path],capture_output=True);assert q.returncode
  # A passed descriptor must be a same-owner stream socket, never an arbitrary file.
  with connect() as s:
   s.sendall(header(1));assert ack(s)==0
   data=header(15,b'\0'+struct.pack('!III',0,0,1)+b'localhost\0')
   with open(regular,'r+b') as sentinel:
    s.sendall(data[:-1]);s.sendmsg([data[-1:]],[ (socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array('i',[sentinel.fileno()])) ])
    assert s.recv(1)==b''
   assert pathlib.Path(regular).read_text()=='sentinel'
  print('done: DNS IPv4/IPv6/both/queryrecord, shared SCM_RIGHTS, malformed inputs, async errors, endpoint ownership safety')
 finally:p.terminate();p.wait(timeout=3)

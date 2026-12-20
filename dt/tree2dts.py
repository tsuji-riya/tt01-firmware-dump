import os,sys,struct,re
def prop(p):
    b=open(p,'rb').read()
    if not b: return ''
    if b[-1]==0 and all(32<=c<127 or c==0 for c in b) and b[0]!=0 and b'\0\0' not in b:
        return ' = '+', '.join('"%s"'%s.decode() for s in b[:-1].split(b'\0'))
    if len(b)%4==0: return ' = <'+' '.join('0x%x'%x for x in struct.unpack('>%dI'%(len(b)//4),b))+'>'
    return ' = ['+' '.join('%02x'%c for c in b)+']'
def walk(d,ind,name):
    print('\t'*ind+name+' {')
    for e in sorted(os.listdir(d)):
        p=os.path.join(d,e)
        if e in('name','phandle') and os.path.isfile(p) and e=='name': continue
        if os.path.isdir(p): continue
        print('\t'*(ind+1)+e+prop(p)+';')
    for e in sorted(os.listdir(d)):
        p=os.path.join(d,e)
        if os.path.isdir(p): walk(p,ind+1,e)
    print('\t'*ind+'};')
print('/dts-v1/;'); walk(sys.argv[1],0,'/')

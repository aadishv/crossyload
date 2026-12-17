import xml.etree.ElementTree as ET, re, sys
angle=set(re.findall(r'"(gl\w+)"', open('loader/angle_symbols.h').read()))
root=ET.parse('deps/gl.xml').getroot()
size={'GLenum':4,'GLboolean':1,'GLbitfield':4,'GLbyte':1,'GLubyte':1,'GLshort':2,'GLushort':2,'GLint':4,'GLuint':4,'GLsizei':4,'GLfloat':4,'GLclampf':4,'GLdouble':8,'GLfixed':4,'GLint64':8,'GLuint64':8,'GLintptr':8,'GLsizeiptr':8,'GLhalf':2,'GLchar':1,'GLsync':8,'GLeglImageOES':8,'GLclampx':4,'GLhandleARB':4,'GLDEBUGPROC':8}
flt={'GLfloat','GLclampf','GLdouble'}
out=[]
for cmd in root.iter('command'):
    pn=cmd.find("proto/name")
    if pn is None: continue
    name=pn.text
    if name not in angle: continue
    params=[]
    for p in cmd.findall('param'):
        txt=''.join(p.itertext()); ptype=p.find('ptype')
        if '*' in txt: params.append(('ptr',8,False))
        else:
            t=ptype.text if ptype is not None else 'GLint'
            params.append((t,size.get(t,8),t in flt))
    gi=fi=0; a=0; d=0; mism=False; info=[]
    for t,s,f in params:
        if f:
            if fi<8: fi+=1; continue
        else:
            if gi<8: gi+=1; continue
        # stack arg
        a=(a+7)//8*8; aoff=a; a+=8
        d=(d+s-1)//s*s; doff=d; d+=s
        info.append((t,aoff,doff))
        if aoff!=doff: mism=True
    if mism: out.append((name,info))
for n,i in out: print(n,i)

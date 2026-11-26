import sys
def bal(path):
    s=open(path,encoding='utf-8',errors='replace').read(); i=0; n=len(s); d=0; mind=0
    while i<n:
        c=s[i]
        if s.startswith('//',i): i=s.find('\n',i); i=n if i<0 else i; continue
        if s.startswith('/*',i): j=s.find('*/',i+2); i=n if j<0 else j+2; continue
        if c in '"\'':
            q=c; i+=1
            while i<n and s[i]!=q:
                i+= 2 if s[i]=='\\' else 1
            i+=1; continue
        if c=='{': d+=1
        elif c=='}': d-=1; mind=min(mind,d)
        i+=1
    return d,mind
for p in sys.argv[1:]: print(p, bal(p))

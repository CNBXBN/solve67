"""Optional independent checks. Run python verify.py PATH_TO_EXECUTABLE [GPU_INDEX]."""
import re, sys, json, subprocess
from fractions import Fraction
from pathlib import Path
from functools import lru_cache

def evaluate(expr):
    ops, stack = [], []
    rank = {'+':1, '-':1, '*':2, '/':2, '(':0}
    def reduce():
        op=ops.pop()
        y,x=stack.pop(),stack.pop()
        if op=='+': z=x+y
        elif op=='-': z=x-y
        elif op=='*': z=x*y
        else: z=x/y
        stack.append(z)
    for token in re.findall(r'\d+|[()+*/-]',expr):
        if token.isdigit(): stack.append(Fraction(int(token)))
        elif token=='(': ops.append(token)
        elif token==')':
            while ops[-1]!='(': reduce()
            ops.pop()
        else:
            while ops and rank[ops[-1]]>=rank[token]: reduce()
            ops.append(token)
    while ops: reduce()
    assert len(stack)==1
    return stack.pop()

@lru_cache(None)
def best(s):
    table={(Fraction(int(s)),3):0}
    for k in range(1,len(s)):
        for (x,u),a in best(s[:k]).items():
            for (y,v),b in best(s[k:]).items():
                for op in '+-*/':
                    if op=='/' and not y: continue
                    r=1 if op in '+-' else 2
                    w=a+b+1+2*(u<r)+2*(v<r or (v==r and op in '-/'))
                    val=x+y if op=='+' else x-y if op=='-' else x*y if op=='*' else x/y
                    key=(val,r)
                    if table.get(key,999)>w: table[key]=w
    return table

exe=str(Path(sys.argv[1]).resolve())
devices=json.loads(subprocess.check_output([exe,'--devices']))
print(devices)
for s in ['67','0','067','123','1122','6677','145879','683912','153497','123456','517023','111111','999999','7654321','3587909523','1145141919810','1000100000010','1010100000000']:
    for idx in ['-1']+sys.argv[2:]:
        result=json.loads(subprocess.check_output([exe,'--solve',s,idx],timeout=60))
        assert result['done'] and not result['error']
        if idx!='-1': assert result['gpu']==2 and result['tested']>0
        out=result['list']
        assert len(set(out))==len(out)
        assert out==sorted(out,key=len)
        for f in out:
            assert re.fullmatch(r'[0-9()+*/-]+',f) and re.sub('[^0-9]','',f)==s and evaluate(f)==67,f
        shortest=len(out[0])-len(s) if out else None
        if len(s)<=7:
            reference=min((c for (v,_),c in best(s).items() if v==67),default=None)
            assert shortest==reference,(s,shortest,reference)
        if idx=='-1': baseline=shortest
        else: assert baseline==shortest
        print(s,idx,len(out),shortest,result['time'],flush=True)
for s in ['','-1','3.1','1145141919811','10000000000000','0a']:
    assert subprocess.run([exe,'--solve',s]).returncode==2
print('PASS')

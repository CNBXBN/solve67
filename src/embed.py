from pathlib import Path
import base64
p = Path(__file__).resolve().parent
html = (p/"ui.html").read_text(encoding="utf-8").replace("@@SCRIPT@@",(p/"ui.js").read_text(encoding="utf-8")).replace("@@MUSIC@@",base64.b64encode((p/"pulse.mp3").read_bytes()).decode())
with open(p/"assets.hpp","w",encoding="utf-8",newline="\n") as f:
    f.write('static const char html_data[] =\n')
    for i in range(0,len(html),4000):
        f.write('R"app67('+html[i:i+4000]+')app67"\n')
    f.write(';\n')

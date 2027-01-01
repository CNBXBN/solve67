'use strict';
const $=id=>document.getElementById(id), digits=$('digits'),device=$('device'),start=$('start'),formula=$('formula'),track=$('track');
const text=(id,value)=>$(id).textContent=value, attr=(id,value)=>$(id).setAttribute('href','#'+value);
let running=false,ready=false,items=[],input='',last=null,cap=5000,page=0,filtered=[],toastTimer,boost=0;
async function api(path){
 const r=await fetch(path,{method:'POST',cache:'no-store'});
 if(!r.ok)throw Error(r.status);
 return r.json();
}
function toast(s){
 clearTimeout(toastTimer);let box=$('toast');(document.querySelector('dialog[open]')||document.body).append(box);
 box.hidden=false;box.textContent=s;toastTimer=setTimeout(()=>box.hidden=true,1750);
}
function status(s,live=false){text('status',s);$('status').classList.toggle('on',live)}
const art=document.querySelector('.art');
let winAt=-10000;
function reset(){
 art.className='art';winAt=-10000;
 items=[];last=null;formula.className='wait';text('formula','点击「开始计算」或按 Enter 键，查找符号最少的解法。');
 text('time','—');text('timeLabel','用时');status('等待计算');$('others').disabled=$('copy').disabled=true;
 text('foot','相邻数字可拼接，只允许使用 + − × ÷ 和括号。');
}
function check(){
 const d=digits.value;
 let warn=!d?'请输入数字。':!/^[0-9]+$/.test(d)?'只允许输入 0 至 9 的数字。':d.length>13||Number(d)>1145141919810?'最多 13 位，数值不能超过 1145141919810。':'';
 text('warn',warn);$('warn').hidden=!warn;$('clear').hidden=!d;
 digits.setAttribute('aria-invalid',!!warn);return !warn;
}
digits.oninput=()=>{reset();check()};
$('clear').onclick=()=>{digits.value='';reset();$('clear').hidden=true;$('warn').hidden=true;digits.focus()};
digits.onfocus=()=>digits.select();document.addEventListener('keydown',e=>{if(running||document.querySelector('dialog[open]')||e.target!==document.body||!ready)return;if(e.key==='Enter'){e.preventDefault();compute(5000)}else if(/^[0-9]$/.test(e.key)&&!e.ctrlKey&&!e.altKey&&!e.metaKey){digits.focus();digits.select()}});
device.onchange=()=>attr('chip',device.value==='-1'?'cpu':'gpu');
$('rules').onclick=()=>$('help').showModal();
$('example').onclick=()=>{if(!running){digits.value='3587909523';reset();check();$('help').close();digits.focus()}};
document.querySelectorAll('.close').forEach(el=>el.onclick=()=>el.closest('dialog').close());
function fmt(ms){return ms>=1000?(ms/1000).toFixed(3)+' s':ms.toFixed(2)+' ms'}
function pretty(f){return f.replace(/[+\-*/]/g,c=>' '+({'-':'−','*':'×','/':'÷','+':'+'}[c])+' ')}
function cost(f){return f.length-input.length}
function update(j){
 last=j;items.push(...j.list);
 let has=items.length>0;
 text('timeLabel',has?'首解用时':'用时');text('time',fmt(has?j.first:j.time));
 let dev=j.gpu===2?'GPU + CPU':j.gpu===-1?'GPU 不可用，已转 CPU':'CPU';
 if(has){
 if(formula.className){
 formula.className='';let line=document.createElement('span');line.textContent=pretty(items[0]);let goal=document.createElement('span');goal.className='green';goal.textContent=' = 67';line.append(goal);formula.replaceChildren(line);boost=1;
 }
 if(art.classList.contains('searching')){art.className='art solved';winAt=performance.now()}
 $('copy').disabled=false;
 status(dev+' · 最少 '+cost(items[0])+' 个符号 · '+(j.stopped?'已停止，':'')+'已收集 '+items.length.toLocaleString()+' 条',true);
 }else if(j.done){
 formula.className='wait';text('formula',j.stopped?'已停止计算。':j.error?'计算发生错误，请重试。':'保持数字顺序时，找不到等于 67 的表达式。');
 status(dev+' · '+(j.stopped?'已停止':j.error?'计算失败':'无解'));
 }else status(j.gpu===1?'正在初始化 OpenCL…':dev+' · 正在搜索 '+j.cost+' 个符号的解法',true);
 if(j.done){
 text('foot','总用时 '+fmt(j.time)+(j.tested?' · 显卡已检查 '+j.tested.toLocaleString()+' 个候选式':'')+(has?' · 每个括号计 1 个符号':''));
 $('others').disabled=!has;
 }else if(has)text('foot','已找到最短解，正在搜索其它解法…');
}
function busy(on){
 if(on)art.className='art searching';
 else if(!items.length)art.className='art';
 running=on;for(let e of [device,digits,$('clear'),$('example')])e.disabled=on;
 start.disabled=!ready;start.classList.toggle('busy',on);attr('play',on?'stop':'go');text('startText',on?'停止计算':'开始计算');
}
async function compute(limit){
 if(!ready||running||!check())return;
 reset();input=digits.value;cap=limit;busy(true);text('formula','正在按符号数从少到多搜索…');status('开始计算',true);
 try{
 await api('run/'+input+'/'+device.value+'/'+cap);
 while(true){
 const j=await api('poll/'+items.length);update(j);if(j.done)break;
 await new Promise(resolve=>setTimeout(resolve,75));
 }
 }catch(e){text('formula',e.message==='409'?'上次任务尚未结束，请稍后再试。':'与本机程序的连接已断开，请重新打开软件。');formula.className='wait fail';status('计算中断')}
 finally{busy(false)}
}
$('form').onsubmit=async ev=>{ev.preventDefault();if(running){start.disabled=true;try{await api('cancel')}catch{}return}compute(5000)};
async function copy(f){
 const s=pretty(f)+' = 67';
 try{await navigator.clipboard.writeText(s);toast('已复制结果')}
 catch{let el=document.createElement('textarea');el.value=s;(document.querySelector('dialog[open]')||document.body).append(el);el.select();let ok=document.execCommand('copy');el.remove();toast(ok?'已复制结果':'请手动选中表达式复制')}
}
$('copy').onclick=()=>copy(items[0]);
function render(){
 const n=40,total=Math.max(1,Math.ceil(filtered.length/n));page=Math.max(0,Math.min(total-1,page));
 text('page',(page+1)+' / '+total);$('prev').disabled=!page;$('next').disabled=page+1>=total;
 const list=$('list');list.replaceChildren();
 filtered.slice(page*n,page*n+n).forEach((f,k)=>{
 const el=document.createElement('div');el.className='item row';
 el.innerHTML='<span class="num"></span><code></code><span class="hint hide-sm"></span><button title="复制" aria-label="复制"><svg class="i"><use href="#cp"/></svg></button>';
 el.children[0].textContent=String(page*n+k+1).padStart(2,'0');el.children[1].textContent=pretty(f)+' = 67';el.children[2].textContent=cost(f)+' 个符号';
 el.lastChild.onclick=()=>copy(f);list.append(el);
 });
 list.scrollTop=0;text('count',filtered.length.toLocaleString()+' 条'+(filtered[0]===items[0]?'（含首解）':''));
}
$('prev').onclick=()=>{page--;render()};$('next').onclick=()=>{page++;render()};
$('filter').onchange=()=>{let v=$('filter').value;filtered=v===''?items:items.filter(f=>cost(f)===Number(v));page=0;render()};
$('others').onclick=()=>{
 const filter=$('filter');filter.replaceChildren(new Option('全部符号数',''));
 for(let n of new Set(items.map(cost)))filter.add(new Option(n+' 个符号',n));
 $('deep').hidden=cap!==5000||(!last.stopped&&last.cost>=Math.max(0,3*input.length-5)&&items.length<cap);
 $('filter').onchange();$('solutions').showModal();
};
$('deep').onclick=()=>{$('solutions').close();compute(25000)};
$('save').onclick=()=>{
 const lines=['67计算软件   '+input+'   '+filtered.length+' 条','首解用时 '+fmt(last.first)+'   总用时 '+fmt(last.time),'',...filtered.map(f=>pretty(f)+' = 67')];
 const a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['\ufeff'+lines.join('\r\n')],{type:'text/plain;charset=utf-8'}));
 a.download='67-'+input+'.txt';a.click();setTimeout(()=>URL.revokeObjectURL(a.href),6000);
};
(async()=>{
 try{let d=await api('info');device.options[0].text='CPU 多线程  ·  '+d.cpu+' 线程';
 d.devices.forEach((name,i)=>device.add(new Option('GPU  ·  '+name,i)));
 text('devInfo',d.devices.length?'识别到 '+d.devices.length+' 张显卡':'未检测到 OpenCL 显卡');
 ready=true;busy(false);
 }catch{status('请从程序启动界面');text('devInfo','连接失败')}
})();
setInterval(()=>api('alive').catch(()=>{}),15000);
window.addEventListener('pagehide',()=>navigator.sendBeacon('bye',''));
let muted=false;
track.volume=.25;
const sync=()=>{$('music').classList.toggle('off',track.paused||track.volume===0);text('musicLabel',track.paused||!track.volume?'开启音乐':'音乐')};
track.onplay=track.onpause=sync;track.play().catch(sync);
function awaken(e){if(!muted&&track.paused&&!$('music').contains(e.target))track.play().catch(sync)}
document.addEventListener('pointerdown',awaken);document.addEventListener('keydown',awaken);
$('music').onclick=()=>{if(track.paused||!track.volume){muted=false;if(!track.volume){$('vol').value=25;track.volume=.25}track.play().catch(sync)}else{muted=true;track.pause()}sync()};
$('vol').oninput=e=>{track.volume=Number(e.target.value)/100;muted=!track.volume;if(!muted&&track.paused)track.play().catch(sync);sync()};
const canvas=$('fx'),c=canvas.getContext('2d'),mark=$('mark'),reduced=matchMedia('(prefers-reduced-motion: reduce)').matches;
let lastFrame=0;
const sparks=Array.from({length:180},()=>[Math.random()*6.283,Math.random(),Math.random(),Math.random()]);
function paint(now){
 if(!reduced)requestAnimationFrame(paint);
 if(now-lastFrame<32&&lastFrame)return;
 lastFrame=now;
 let w=canvas.clientWidth,h=canvas.clientHeight,r=Math.min(2,devicePixelRatio||1);
 if(!w||!h)return;
 if(canvas.width!==Math.round(w*r)||canvas.height!==Math.round(h*r)){canvas.width=w*r;canvas.height=h*r}
 c.setTransform(r,0,0,r,0,0);c.clearRect(0,0,w,h);c.save();c.translate(w*.5,h*.51);
 let t=now/1000,pulse=track.paused||reduced?0:Math.exp(-(track.currentTime%0.5)*11);
 boost*=.91;
 mark.style.transform='rotate(-7deg) skew(-7deg) scale('+(1+.014*pulse+.047*boost)+')';
 c.globalCompositeOperation='lighter';
 for(let i=0;i<12;i++){
 c.save();c.rotate(i*1.79+.37+.09*Math.sin(t*.45+i));let y=Math.sin(i*11+t*.28)*h*.42;
 let width=i%4===0?13:6;
 let g=c.createLinearGradient(0,y-width,0,y+width);g.addColorStop(0,'#65ff2500');g.addColorStop(.5,'#81ff42');g.addColorStop(1,'#65ff2500');
 c.globalAlpha=(.13+.11*Math.cos(i+t)+.08*pulse)*(i%4===0?1.7:1);c.fillStyle=g;c.fillRect(-w,y-width,2*w,width*2);
 c.globalAlpha*=1.8;c.fillStyle='#b0ff77';c.fillRect(-w,y,2*w,i%4===0?2:1);c.restore();
 }
 c.scale(w/500,h/380);
 const age=(now-winAt)/1000;
 if(age>=0&&age<3.25&&!reduced){
 c.save();c.scale(1,500*h/(380*w));c.rotate(t*.38);
 const alpha=Math.min(1,age*3,(3.25-age)*1.6);
 c.globalAlpha=alpha*.76;c.strokeStyle='#ccffac';
 for(let radius of [153,158,181,185]){
 c.lineWidth=radius===181?2:.9;c.beginPath();c.arc(0,0,radius,0,Math.PI*2);c.stroke();
 }
 for(let a=0;a<120;a++){
 c.rotate(Math.PI/60);c.lineWidth=a%10===0?3:1;
 c.beginPath();c.moveTo(0,178);c.lineTo(0,a%10===0?160:a%2?173:169);c.stroke();
 }
 c.restore();
 }
 for(let [a,z,v,l] of sparks){
 let m=(z+t*(running?.75:.18)*(.4+v))%1,x=Math.cos(a)*1.27,y=Math.sin(a),d=50+225*m,len=(2+v*v*17)*(1+pulse+boost);
 c.globalAlpha=Math.min(1,Math.sin(Math.PI*m)*(.24+l));c.beginPath();c.moveTo(x*d,y*d);c.lineTo(x*(d+len),y*(d+len));c.lineWidth=.55+l*1.45;c.strokeStyle=l>.77?'#ecffcf':'#8bff55';c.stroke();
 }
 c.restore();
}
requestAnimationFrame(paint);if(reduced)window.addEventListener('resize',()=>paint(performance.now()));

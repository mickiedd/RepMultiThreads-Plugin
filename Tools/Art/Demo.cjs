// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Install @resvg/resvg-js per Render.cjs and put FFmpeg with libx264 on PATH.
// node Tools/Art/Demo.cjs [--preview]
// Replay.json is the numeric extract from the 20261215-145433-344 verification.
// Capture.cjs can replace it from another successful 5-client reconnect run.
// The test used -NoLogTimes. Only event order, never time, comes from the logs.
'use strict';
const fs=require('node:fs');
const path=require('node:path');
const os=require('node:os');
const {spawn}=require('node:child_process');
const {once}=require('node:events');
process.env.RAYON_NUM_THREADS='1';
const {Resvg}=require('../../Saved/Art/node_modules/@resvg/resvg-js');
const {root,mint,white,pale,repeat,rect,dot,stroke,halo,shift,text,mono,svg,thumbnail,gallery}=require('./Render.cjs');
const {threads,clients,retired,order,rpcs}=require('./Replay.json');
const total=Object.values(rpcs).reduce((a,b)=>a+b);
const blue='#87b6ff', cyan='#45daff', dim='#436584';
const ease=x=>x<=0?0:x>=1?1:x*x*(3-2*x);
const center=(x,y,s,size,weight=600,c=white)=>text(x,y,s,size,weight,c,-1,'middle');
const label=(x,y,s,c=pale,size=32)=>mono(x,y,s,size,c,1,'middle');
const rule=(y=886)=>stroke(`M104 ${y}H1816`,dim,1.6,.85);
const reveal=(t,content,duration=.35)=>{
  const k=ease(t/duration);
  return !k?'':k===1?content:shift(0,18*(1-k),content,`opacity="${k}"`);
};
const node=(x,y,c,r=18)=>dot(x,y,r,c)+dot(x,y,r*.52,'#09182c');
const check=(x,y,c)=>dot(x,y,29,c)+stroke(`M${x-13} ${y}l9 9 17 -19`,'#071728',6,1,'stroke-linecap="round"');
const screen=(section,title,sub,body)=>svg(title,gallery(section,title)+
  text(104,313,sub,40,400,pale,-.6)+body);
const splash=thumbnail().replace('UNREAL ENGINE   /   C++ PLUGIN','TEST LOG REPLAY   /   WIN64')
  .replace('Multithreaded replication','5 clients on UE 5.8.4')
  .replace('for dedicated servers','Dedicated server on loopback');

function reconnect(t) {
  const steps=[
    ['WARMUP',`Player ${retired}`,'Client 1 connects',blue],
    ['LOGOUT',`Player ${retired}`,'Server closes session',cyan],
    ['READY',`Player ${clients[0].player}`,'New session confirmed',mint]
  ];
  const k=ease((t-.35)/2.15);
  let body=stroke('M384 610H1536',dim,5);
  if(k>0) body+=stroke(`M384 610h${1152*k}`,mint,5)+halo(384+1152*k,610,94,70,'jade',.49)+dot(384+1152*k,610,11,white);
  steps.forEach(([status,name,summary,c],i)=>{
    const x=384+i*576;
    body+=node(x,610,dim,26)+label(x,430,status,pale,34);
    body+=reveal(t-[.13,1.31,2.25][i],
      center(x,542,name,80,700,c)+node(x,610,c,26)+center(x,722,summary,42));
  });
  return screen('01  /  CONNECTION','Client 1 reconnects',
    'The same client process returns with a new player ID and wire session.',
    body+rule()+label(960,977,'UE 5.8.4   /   WIN64   /   HEADLESS IPv4 LOOPBACK   /   ILLUSTRATIVE TIMING',pale,32));
}

function workers(t) {
  const lanes=[
    ['Properties  /  Tier 1',threads.ObjPlayer_Tier1,mint],
    ['Properties  /  Tier 2',threads.ObjPlayer_Tier2,mint],
    ['Properties  /  Tier 3',threads.ObjPlayer_Tier3,mint],
    ['Properties  /  Tier Max',threads.ObjPlayer_TierMax,mint],
    ['RPC queue',threads.RPCs,cyan],['Variables',threads.Variables,blue],
    ['Network send',threads.Main,'#b5a5ff'],['RPC profiling',threads.Profile,white]
  ];
  let body='';
  for(let i=0;i<8;i++) {
    const [name,id,color]=lanes[i], x=i<4?105:1030,y=484+(i%4)*104;
    const u=t-.22-i*.16;
    if(i%4===0) body+=mono(x,397,'TRACED ACTIVITY',30,pale,1)+mono(x+773,397,'THREAD ID',30,pale,1,'end');
    body+=shift(x,y,
      stroke('M0 -62H773',dim,1.5,.66)+text(0,10,name,42,600,white,-.4)+
      stroke('M474 -3H585',dim,3)+node(585,-3,dim,12)+
      reveal(u,stroke('M474 -3H585',color,3)+node(585,-3,color,12)+mono(773,14,id,51,color,0,'end',700)));
  }
  return screen('02  /  SERVER TRACE','Eight workers handled traffic',
    `Game thread ${threads.Game} compared values. Separate workers queued properties and RPCs.`,
    body+rule()+reveal(t-1.95,label(960,979,`RMT_TRACE_WORKER path=RpcQueued type=ERepFun_RPCs id=${threads.RPCs}`,mint,34)));
}

function reports(t) {
  const n=Math.max(0,Math.min(30,Math.floor((t-.48)*6.5)+1));
  let body=mono(105,410,'CLIENT',29,pale,1)+mono(331,410,'RECEIVE ID',29,pale,1);
  for(let r=0;r<6;r++) body+=label(654+r*213,410,`ROUND ${r+1}`,pale,29);
  clients.forEach((client,i)=>{
    const y=484+i*85;
    body+=rule(y-46)+text(105,y+8,`Client ${i+1}`,40,600,white,-.6)+mono(456,y+8,client.receiver,41,blue,1,'middle');
    client.sums.forEach((sum,r)=>{
      const index=order.indexOf(i+1,r*5), x=654+213*r;
      body+=index<n?
        (index===n-1 && n<30 ? halo(x,y-3,117,65,'jade',.32):'')+
          mono(x,y+8,sum,42,mint,0,'middle',700):
        dot(x,y-6,6,dim);
    });
  });
  body+=rule()+mono(107,978,`${n} / 30`,53,mint,0,'start',700)+text(351,976,'reports accepted',42,600)+
    mono(1024,978,`${n*5} / 150`,53,mint,0,'start',700)+text(1336,976,'actor checks',42,600);
  return screen('03  /  PROPERTY CHECKS','Five clients report back',
    'Each checksum covers five actors. Reports appear in server log order with illustrative timing.',body);
}

function calls(t) {
  const kinds=[['Multicast',rpcs.multicast,mint],['Skip owner',rpcs.observer,cyan],
    ['Owner only',rpcs.owner,blue],['Unreliable pulse',rpcs.pulse,'#b5a5ff']];
  let body='';
  kinds.forEach(([name,count,color],i)=>{
    const y=467+109*i, k=ease((t-.25-i*.25)/.95);
    body+=text(105,y+10,name,45,600,white,-.6)+
      repeat(25,j=>rect(492+25*j,y-24,19,40,j<Math.floor(k*count/5)?color:'#183351'))+
      reveal(t-1.03-i*.25,mono(1265,y+11,count,53,color,0,'end',700));
  });
  body+=stroke('M1345 407V818',dim,2)+reveal(t-2,center(1597,621,total,176,700,mint)+
    center(1597,702,'client deliveries',47));
  return screen('04  /  RPC DELIVERY','Five updates after the snapshot',
    `Thread ${threads.RPCs} queued RPCs. Thread ${threads.Main} sent them to the clients.`,
    body+rule()+text(104,972,'Each segment represents five logged deliveries. Unreliable pulses can drop on a live network.',38,400,pale,-.4));
}

function result(t) {
  let body='';
  clients.forEach(({receiver},i)=>{
    const x=277+342*i;
    body+=center(x,504,`Client ${i+1}`,49,600)+label(x,583,`Thread ${receiver}`,blue,32)+
      reveal(t-.20-i*.18,check(x,690,mint)+label(x,791,'PASS',mint,41));
  });
  return screen('05  /  VERIFICATION','All six rounds passed',
    'Each receive thread processed properties and RPCs. All five clients verified the final state.',
    body+rule()+reveal(t-1.35,label(960,981,'RMT_SMOKE_SERVER_PASS clients=5 rounds=6',mint,44)));
}

const scenes=[[3,()=>splash],[4.5,reconnect],[5.5,workers],[6.5,reports],[5.5,calls],[4.5,result]];
const fps=24, folder=path.join(root,'Saved/Fab'), preview=process.argv.includes('--preview');
const fonts=['segoeui','seguisb','segoeuib','seguibl','consola','consolab'].map(f=>`C:/Windows/Fonts/${f}.ttf`);
function render(source,width=1920) {
  return new Resvg(source,{fitTo:{mode:'width',value:width},font:{loadSystemFonts:false,fontFiles:fonts}}).render();
}
async function video() {
  os.setPriority(0,os.constants.priority.PRIORITY_BELOW_NORMAL);
  fs.mkdirSync(folder,{recursive:true});
  if(preview) {
    scenes.forEach(([seconds,draw],i)=>fs.writeFileSync(path.join(root,'Saved/Art',`Demo-${i}.png`),
      render(draw(seconds-.6),960).asPng()));
    return;
  }
  const dest=path.join(folder,'RepMultiThreads-Demo.mp4');
  const ff=spawn('ffmpeg',['-hide_banner','-loglevel','error','-y','-filter_threads','1','-threads','2',
    '-f','rawvideo','-pixel_format','rgba','-video_size','1920x1080','-framerate',String(fps),'-i','pipe:0',
    '-an','-vf','format=yuv420p','-c:v','libx264','-threads','2','-preset','veryfast','-crf','17',
    '-maxrate','2300k','-bufsize','3200k','-movflags','+faststart','-metadata','title=RepMultiThreads | UE 5.8.4 network test',dest],
    {windowsHide:true,stdio:['pipe','ignore','inherit']});
  const done=once(ff,'close');
  if(ff.pid) os.setPriority(ff.pid,os.constants.priority.PRIORITY_BELOW_NORMAL);
  try {
    for(const [seconds,draw] of scenes) {
      let last, frame;
      for(let i=0;i<seconds*fps;i++) {
        const t=i/fps, k=Math.max(1-ease(t/.2),ease((t-seconds+.23)/.23));
        let src=draw(t);
        if(k>0 && src!==splash) src=src.replace('</svg>',rect(0,0,1920,1080,'#050a17',`opacity="${k}"`)+'</svg>');
        if(src!==last) { frame=render(src).pixels; last=src; }
        if(!ff.stdin.write(frame)) await once(ff.stdin,'drain');
      }
      console.log(`Rendered ${draw.name} (${seconds}s)`);
    }
  } finally { ff.stdin.end(); }
  if((await done)[0]!==0) throw Error('FFmpeg failed');
  const bytes=fs.statSync(dest).size;
  if(bytes>10000000) throw Error('Video is over the delivery budget');
  console.log(`${dest} (${bytes} bytes)`);
}
video().catch(error=>{console.error(error);process.exitCode=1;});

// Copyright 2026 Mickie Zhou. All Rights Reserved.
// From the checkout, on Windows with Segoe UI and Consolas installed:
//   npm install --prefix Saved/Art --no-fund --no-audit @resvg/resvg-js@2.6.2
//   node Tools/Art/Render.cjs
// Full editable SVGs and small previews are written to Saved/Art.
'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { Resvg } = require('../../Saved/Art/node_modules/@resvg/resvg-js');
const root = path.resolve(__dirname, '../..');
const icon = fs.readFileSync(path.join(__dirname, 'Icon128.svg'), 'utf8');
const mark = icon.match(/<g id="paths"[\s\S]+?<\/g>/)[0];
const mint = '#63ffcf', white = '#edf9ff', blue = '#478aff', pale = '#b6c9df';
const repeat = (times, fn) => Array.from({length:times}, (_,i)=>fn(i)).join('\n');
const group = (transform, content, attr='') => `<g transform="${transform}" ${attr}>${content}</g>`;
const shift = (x,y,content,attr) => group(`translate(${x} ${y})`, content, attr);
const shape = (d, fill, attr='') => `<path d="${d}" fill="${fill}" ${attr}/>`;
const stroke = (d, color, width=1, alpha=1, attr='') =>
  shape(d,'none',`stroke="${color}" stroke-width="${width}" opacity="${alpha}" ${attr}`);
const dot = (x,y,r,color,attr='') => `<circle cx="${x}" cy="${y}" r="${r}" fill="${color}" ${attr}/>`;
const rect = (x,y,w,h,color,attr='') => `<rect x="${x}" y="${y}" width="${w}" height="${h}" fill="${color}" ${attr}/>`;
const text = (x,y,value,size,weight=400,color=white,tracking=0,anchor='start',font='Segoe UI') =>
  `<text x="${x}" y="${y}" fill="${color}" font-size="${size}" font-family="${font}" text-anchor="${anchor}" font-weight="${weight}" letter-spacing="${tracking}">${value}</text>`;
const mono = (x,y,value,size,color=mint,tracking=2,anchor='start',weight=400) =>
  text(x,y,value,size,weight,color,tracking,anchor,'Consolas');
const paint = id=>`url(#${id})`;
const stops = entries=>entries.map(([offset,color,opacity=1])=>`<stop offset="${offset}" stop-color="${color}" stop-opacity="${opacity}"/>`).join('');
const gradient = (id,entries,axis='x2="1" y2="0"') =>
  `<linearGradient id="${id}" ${axis}>${stops(entries)}</linearGradient>`;
const radial = (id,color) => `<radialGradient id="${id}">${stops([[0,color,1],[.45,color,.4],[1,color,0]])}</radialGradient>`;
const halo = (x,y,w,h,id,alpha=1)=>`<ellipse cx="${x}" cy="${y}" rx="${w}" ry="${h}" fill="url(#${id})" opacity="${alpha}"/>`;
const defs = `<defs>
  ${icon.match(/<defs>([\s\S]+?)<\/defs>/)[1]}
  ${radial('jade', '#15ffd6')}
  ${radial('azure', '#217aff')}
  ${radial('ink', '#030918')}
  ${radial('shine', '#c8fffd')}
  ${gradient('night',[[0,'#050a17'],[.55,'#081429'],[1,'#091d32']], 'x2="1" y2=".4"')}
  ${gradient('fade',[[0,'#050a17',1],[.22,'#050a17',.96],[.42,'#050a17',.84],[.57,'#050a17',0]])}
  ${gradient('glass',[[0,'#214663'],[.48,'#091126'],[.5,'#03091b'],[1,'#0e3f50']])}
  ${gradient('face',[[0,'#16394c'],[.48,'#071326'],[.85,'#111d35'],[1,'#23344c']],'x2=".4" y2="1"')}
  ${gradient('metal',[[0,'#5b8598'],[.15,'#22375b'],[.35,'#273d55'],[.5,'#6784a3'],[.57,'#172b40'],[.9,'#2b5c6e'],[1,'#97ecf9']])}
  ${gradient('rim',[[0,'#4581ff'],[.25,'#8dbbff'],[.38,'#17409a'],[.66,'#1667af'],[.92,'#52f6fa'],[1,'#e8fffe']])}
  ${gradient('minttype',[[0,'#88ffe1'],[1,'#38e8cc']],'x2=".85" y2=".35"')}
  ${[5,14,28].map(r=>`<filter id="blur${r}" x="-.8" y="-.8" width="2.6" height="2.6"><feGaussianBlur stdDeviation="${r}"/></filter>`).join('')}
</defs>`;
const blur = (content,r=14,alpha=.45)=>`<g filter="url(#blur${r})" opacity="${alpha}">${content}</g>`;
const svg = (title,content)=>`<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1920 1080" width="1920" height="1080">
<title>${title}</title>
${defs}
${content}
</svg>`;
const output = (name,source,size,location) => {
  if(process.argv.length>2 && !process.argv.slice(2).includes(name)) return;
  const out = path.join(root,location), saved = path.join(root,'Saved/Art');
  fs.mkdirSync(out,{recursive:true});
  const render = value => new Resvg(source,{fitTo:{mode:'width',value}, font:{loadSystemFonts:false,
    fontFiles:['segoeui','seguisb','segoeuib','seguibl','consola','consolab'].map(f=>`C:/Windows/Fonts/${f}.ttf`)
  }}).render().asPng();
  fs.writeFileSync(path.join(out,name+'.png'),render(size));
  fs.writeFileSync(path.join(saved,name+'.svg'),source);
  fs.writeFileSync(path.join(saved,name+'.png'),render(size===128?32:960));
};

// A projection of the traces and copper layers, using the same coordinate
// system for the top, the exposed front edges and the outgoing signals.
const isoY = .59;
const iso = content=>group(`matrix(1 ${isoY} -1 ${isoY} 0 0)`,content);
const square = (r,c) => `M${-r+c} ${-r}H${r-c}l${c} ${c}V${r-c}l${-c} ${c}H${-r+c}l${-c} ${-c}V${-r+c}Z`;
function layer(r, depth, y, top, edge, highlight, width=2, c=24) {
  const d = square(r,c);
  const s = 2*r-c, a = isoY*c, b = isoY*s;
  const front = `M${-s} ${a} L${-c} ${b} H${c} L${s} ${a}`;
  return shift(0,y,
    shape(front+`v${depth}L${c} ${b+depth}H${-c}L${-s} ${a+depth}Z`,edge)+
    rect(-s,-a,2*s,depth+2*a,edge)+
    iso(shape(d,top)+stroke(d,highlight,width))+
    shift(0,depth,stroke(front,highlight,width*.7,.6)));
}

function motherboard() {
  let grid = '', routes = '', packets = '', pads = '';
  for(let i=-32;i<=32;i++) {
    const j = i*34;
    grid += stroke(`M${j} -1024V1024 M-1024 ${j}H1024`,'#6091bc',.9,.12);
  }
  for(let side=0;side<4;side++) {
    let linework = '', signals = '', details = '';
    const aquaSide = side===0 || side===3;
    for(let i=0;i<22;i++) {
      const lane = i*20-210, sign = Math.sign(lane);
      const t = 298+(i<11?i:21-i)*13+(i>10?14:0);
      const h = sign*(i%3===0?120:78);
      const d = `M210 ${lane} H${t} l${Math.abs(h)} ${h} H1060`;
      const active = [2,3,7,10,12,16,19].includes(i);
      const tone = aquaSide?(i%3===0?'#39bbff':mint):(i%3===0?'#a4e2ff':blue);
      linework += stroke(d,'#020615',10,.9)+stroke(d,aquaSide?'#123e53':'#152a49',6);
      if(active) {
        linework += stroke(d,tone,3,.74);
        const x = t+Math.abs(h)+28+(i*71+side*47)%176;
        signals += stroke(`M${x} ${lane+h}h${10+(i%4)*10}`,white,4);
      }
      details += rect(242,lane-4,36+((i+side)%3)*8,8,'#315578')+rect(246,lane-3,15,6,active?tone:'#4e748f');
      for(let n=0;n<3;n++) {
        const x=300+(i*11+side*21+n*47)%182;
        details += dot(x,lane+9,2.4,'#31516b')+dot(x,lane+9,1.1,'#040a1b');
      }
    }
    const rotate=`rotate(${90*side})`;
    routes+=group(rotate,linework);
    packets+=group(rotate,signals);
    pads+=group(rotate,details);
  }
  return iso(grid+routes+pads)+blur(iso(packets),14,.9)+iso(packets);
}

function chip() {
  let parts = '';
  for(let i=3;i>=0;i--) {
    const y = i*52;
    const r = 202+i*4;
    const color = [mint,'#5be0ff','#409bff','#456bff'][i];
    const neon = iso(stroke(square(r-3,24),color,5));
    parts += shift(0,y+31,blur(neon,14,.92)+neon);
    parts += layer(r,24,y,paint('glass'),paint('glass'),paint('rim'),2);
    for(const side of [-1,1]) {
      parts+=group(`translate(0 ${y+14}) scale(${side} 1) skewY(-30.54)`,
        repeat(35,k=>rect(41+9*k,2*r*isoY-5,5,8,k%6===1?color:'#55718e',`opacity="${k%6===1?1:.44}"`)));
    }
  }
  const embossed = iso(group('scale(2.87) translate(-64 -64)',mark));
  return parts+
    layer(196,30,-25,paint('face'),paint('metal'),paint('rim'),2)+
    layer(189,10,-34,paint('face'),paint('glass'),'#739aaf',1)+
    shift(0,-34,iso(stroke(square(178,22),'#508094',1,.53)))+
    shift(0,-34,blur(embossed,28,.5)+blur(embossed,5,.44)+embossed);
}

function thumbnail() {
  const art = shift(1401,420,
    halo(210,-230,750,520,'jade',.23)+halo(-180,330,780,490,'azure',.48)+
    shift(0,224,motherboard())+
    halo(0,245,520,330,'ink',.86)+
    layer(245,21,199,paint('face'),paint('glass'),paint('rim'),2,18)+
    shift(0,190,iso(stroke(square(234,18),'#336583',1)+stroke(square(226,18),'#75adc1',2)))+
    halo(-110,192,360,232,'azure',.48)+halo(155,140,338,208,'jade',.5)+
    chip()+
    halo(378,6,70,60,'jade',.52)+halo(378,6,123,2,'shine',.87)+
    halo(-390,195,102,90,'azure',.65)+halo(-390,195,84,2,'shine',.87));
  return svg('RepMultiThreads for Unreal Engine',
    rect(0,0,1920,1080,paint('night'))+art+rect(0,0,1920,1080,paint('fade'))+
    shift(105,0,
      group('translate(5 213) skewX(-28)',repeat(3,i=>rect(i*18,0,10,28,[blue,white,mint][i])))+
      mono(80,239,'UNREAL ENGINE   /   C++ PLUGIN',32,mint,3)+
      text(-10,445,'RepMulti',205,700,white,-8)+
      text(-4,660,'Threads',205,700,paint('minttype'),-8)+
      text(0,784,'Multithreaded replication',56,600,white,-1.5)+
      text(0,852,'for dedicated servers',56,400,pale,-1.5)));
}

function propertyPreview() {
  const source = fs.readFileSync(path.join(root, 'Tests/Host/Source/RmtHost/RmtGameMode.cpp'), 'utf8');
  const fields = [
    ['PUBLIC', 'Sequence', 'All relevant clients', '#74d6ff'],
    ['PRIVATE', 'OwnerValue', 'Owner only', '#63ffcf'],
    ['SIMULATED', 'ObserverValue', 'Observers only', '#ffcb89']
  ];
  const label = (x,y,value,size,color='#edf9ff',weight=400,mono=false) =>
    `<text x="${x}" y="${y}" font-size="${size}" font-family="${mono?'Courier New':'Arial'}" font-weight="${weight}" fill="${color}">${value}</text>`;
  let body = label(102,115,'RepMultiThreads',76,'#edf9ff',700) +
    label(1290,99,'UNREAL ENGINE   /   C++   /   WIN64',29,'#63ffcf',700) +
    label(102,267,'Choose who receives each property',88,'#edf9ff',700) +
    label(106,365,'RmtHost   /   RmtGameMode.cpp   /   ARmtProbe::PostActorCreated()',34,'#b6c9df',400,true);
  fields.forEach(([mode,field,audience,color],i)=>{
    const code = `REGISTER_ASYNC_${mode}_PROPERTY(${field});`;
    if (!source.split(/\r?\n/).some(line => line.trim() === code)) throw Error(code);
    const y = 420 + 162*i;
    body += `<rect x="104" y="${y}" width="1712" height="135" rx="14" fill="#112942"/>
      <rect x="104" y="${y}" width="8" height="135" fill="${color}"/>` +
      label(147,y+82,code,37,color,700,true) +
      label(1315,y+82,audience,41,'#edf9ff',700);
  });
  body += label(105,992,'Dedicated server',42,'#edf9ff',700) +
    label(518,992,'→   Worker threads   →   UDP   →   Client game thread',42,'#63ffcf',700);
  const preview = `<svg xmlns="http://www.w3.org/2000/svg" width="1920" height="1080">
    <rect width="1920" height="1080" fill="#071426"/>${body}</svg>`;
  fs.writeFileSync(path.join(root,'Fab/Media/Thumbnail.png'), new Resvg(preview).render().asPng());
}

function gallery(kicker,title) {
  return rect(0,0,1920,1080,paint('night'))+
    halo(1760,-55,830,640,'jade',.13)+halo(56,1040,1020,780,'azure',.085)+
    repeat(8,i=>stroke(`M${1190+i*19} -5 l94 94h138l139 139h370`,'#4bd8e1',1.5,i%3===1?.14:.06))+
    shift(104,0,
      group('translate(6 74) skewX(-28)',repeat(3,i=>rect(i*17,0,9,26,[blue,white,mint][i])))+
      mono(80,97,kicker,30,mint,3)+
      text(-4,236,title,104,700,white,-4.1))+
    text(1822,104,'RepMultiThreads',38,700,white,-1,'end')+
    group('translate(1432 45) scale(.67)',mark);
}

function architecture() {
  const colors = [mint,mint,mint,mint,'#40caff','#6e9fff','#ae94fb','#ddeaff'];
  const elevations = [0,37,74,111,173,235,297,359];
  let stack = halo(0,198,388,390,'azure',.24)+halo(-92,29,265,172,'jade',.22);
  for(let i=7;i>=0;i--) {
    const y=elevations[i], c=colors[i], r=110, bevel=15;
    stack+=layer(r,16,y,paint('face'),paint('glass'),c,2,bevel);
    const rim = iso(stroke(square(r-4,bevel),c,2,.85));
    stack+=shift(0,y,rim+iso(stroke(square(r-10,bevel),'#588aa0',1,.5)));
    for(const side of [-1,1]) {
      stack+=group(`translate(0 ${y}) scale(${side} 1) skewY(-30.54)`,
        repeat(20,k=>rect(23+9*k,2*r*isoY+5,4,6,k%6===1?c:'#57758a',`opacity="${k%6===1?1:.55}"`)));
    }
  }
  stack+=iso(group('scale(1.56) translate(-64 -64)',mark));
  let labels = '';
  for(const [i,name] of [[0,'Properties'],[4,'Variables'],[5,'RPCs'],[6,'Sending'],[7,'Profiling']]) {
    const y=i===0?55.5:elevations[i], color=colors[i];
    labels+=mono(0,y+12,i===0?'4×':'1×',40,color,0)+text(83,y+13,name,40,600,white,-.45);
    labels+=stroke(`M296 ${y} H389`,color,2.5,.72);
    if(i===0) labels+=stroke('M389 0 V111',color,2.5,.72);
  }
  for(let i=0;i<8;i++) {
    const y=elevations[i], c=colors[i];
    labels+=stroke(`M389 ${y} H492`,c,2.5,.74)+dot(492,y,8,c)+dot(492,y,3.5,'#081627');
  }
  const callouts=[
    ['Server game thread','Compares registered properties','and queues RPCs.'],
    ['UDP router','Forwards packets between the','server and connected clients.'],
    ['Client receive worker','Queues updates for the game thread','to apply and run callbacks.']
  ];
  let flow=stroke('M0 7V348','#477394',2);
  for(let i=0;i<3;i++) {
    const [label,line1,line2]=callouts[i], c=[mint,'#40caff','#6e9fff'][i];
    flow+=shift(0,i*169,dot(0,0,13,c)+dot(0,0,6.5,'#0a1a30')+
      text(48,14,label,42,600,white,-.9)+
      text(48,66,line1,33,400,pale,-.2)+text(48,106,line2,33,400,pale,-.2));
  }
  return svg('Default replication workers on a dedicated server',
    gallery('01  /  DEDICATED SERVER','Eight replication workers')+
    shift(820,408,group('scale(.91)',stack))+shift(104,408,group('scale(1 .91)',labels))+shift(1145,353,flow)+
    stroke('M104 903H1818','#42738a',2,.68)+
    mono(104,984,'1 Hz',49,mint,0,'start',700)+
    text(263,980,'Native actor scans on this driver cover spawns, movement and ordinary replicated properties.',35,400,white,-.3));
}

// Use the same two-pair, 100-actor slice and units as the published report.
function benchmark() {
  const [header,...data] = fs.readFileSync(path.join(root,'Tests/Results/UE58-Win64-60Clients.csv'),'utf8').trim().split(/\r?\n/);
  const keys = header.replace(/^\uFEFF/,'').split(',');
  const rows = data.map(line=>Object.fromEntries(line.split(',').map((value,i)=>[keys[i],value])))
    .filter(row=>+row.actors===100 && +row.hz===10 && +row.clients===60);
  const median = (mode,key)=>{
    const samples = rows.filter(row=>row.mode===mode);
    if(samples.length!==2 || new Set(samples.map(row=>row.pair)).size!==2) throw Error('Expected two benchmark pairs');
    const result=(+samples[0][key]+ +samples[1][key])/2;
    if(!(result>0)) throw Error('Missing measure '+key);
    return result;
  };
  const metrics=[
    ['Outbound UDP payload','kB/s','kB_s',1],
    ['RPC callback p95','ms','rpc_p95_ms',2],
    ['Server FPS','','fps',2],
    ['Mean client FPS','','client_fps_mean',2],
    ['Server CPU','Mcycles/s','process_mcycles_s',1]
  ];
  const stockColor='#82aeff';
  let table=text(0,0,'Bars scale within each row',33,400,pale,-.45)+
    text(522,0,'Stock Unreal',36,600,stockColor,-.45)+
    text(1154,0,'Per-tick workers',36,600,mint,-.45);
  for(let i=0;i<metrics.length;i++) {
    const [label,unit,key,prec]=metrics[i], y=95+i*93;
    const values = ['Native','WorkersTick'].map(mode=>median(mode,key));
    const width = 320/Math.max(...values);
    table+=stroke(`M0 ${y-62} H1710`,'#4c7993',1.5,.52)+
      text(0,y,label,36,600,white,-.5)+mono(470,y-1,unit,27,pale,0,'end');
    for(let j=0;j<2;j++) {
      const v=values[j], color=j===0?stockColor:mint;
      const x=522+632*j;
      table+=rect(x,y-30,v*width,32,color)+
        mono(x+550,y+2,v.toLocaleString('en-US',{minimumFractionDigits:prec,maximumFractionDigits:prec}),44,white,-.5,'end',700);
    }
  }
  return svg('60 clients on one dedicated server, 100 active actors',
    gallery('02  /  BENCHMARK','60 clients, 100 active actors')+
    text(104,308,'UE 5.8.4 on Win64   /   One PC over loopback   /   10 Hz workload   /   Medians from two paired runs',34,400,pale,-.1)+
    shift(104,407,table)+
    stroke('M104 910 H1814','#527991',2,.82)+
    text(104,967,'FPS counts uncapped game ticks with rendering off. CPU counts millions of cycles per second across server threads.',33,400,pale,-.25)+
    text(104,1013,'Workers could process each published frame. Native actor scans ran at 1 Hz with workers and every frame on stock.',33,400,pale,-.25));
}
if (require.main === module) {
  output('Icon128',icon,128,'Resources');
  if (process.argv.length === 2 || process.argv.slice(2).includes('Thumbnail')) propertyPreview();
  output('Architecture',architecture(),1920,'Fab/Media');
  output('Benchmark',benchmark(),1920,'Fab/Media');
}
module.exports = { root, mint, white, pale, repeat, rect, dot, stroke, halo, shift, text, mono, svg, thumbnail, gallery };

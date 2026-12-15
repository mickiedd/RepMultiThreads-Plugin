// Copyright 2026 Mickie Zhou. All Rights Reserved.
// node Tools/Art/Capture.cjs <successful five-client IPv4 reconnect verification directory>
// Rebuild the public numeric fixture. No log text, user names, paths or wire IDs are exported.
'use strict';
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');
const dir = process.argv[2];
assert(dir, 'Provide the directory containing server.log and client1.log through client5.log');

function load(peer) {
  const log = fs.readFileSync(path.join(dir,peer+'.log'),'utf8');
  assert.match(log,/LogInit: Engine Version: 5\.8\.4-/);
  assert.match(log,/Binaries\/Win64\//);
  assert.match(log,/-nullrhi\b/);
  assert.match(log,/LogExit: Exiting\./);
  assert.doesNotMatch(log,/RMT_SMOKE_FAIL|Fatal error|Assertion failed|Ensure condition failed|:\s+(Error|Fatal):/);
  return log;
}
function only(log,re) {
  const found = [...log.matchAll(re)];
  assert.equal(found.length,1,`Expected one ${re}${found.length ? ', found '+found.length : ''}`);
  return found[0];
}
const server = load('server');
assert.match(server,/TsRep\.PrimaryListenReady listen_family=IPv4 listen=\[127\.0\.0\.1:/);
only(server,/RMT_SMOKE_SERVER_READY workers=8\b/g);
only(server,/RMT_SMOKE_SERVER_PASS clients=5 rounds=6\b/g);
const threads={};
for(const [,name,id,game] of server.matchAll(/RMT_SMOKE_WORKER type=ERepFun_(\w+) id=(\d+) game=(\d+)/g)) {
  assert(!threads[name] && (!threads.Game || threads.Game===+game));
  threads.Game=+game;
  threads[name]=+id;
}
assert.equal(new Set(Object.values(threads)).size,9);
const trace=(log,event,name,id)=> +only(log,new RegExp(
  `RMT_TRACE_WORKER path=${event} type=ERepFun_${name} id=${id} player=(\\d+)\\b`,'g'))[1];

const clients=[], rpcs={multicast:0,observer:0,owner:0,pulse:0};
const wires = new Map();
let retired;
for(let client=1;client<=5;client++) {
  const log=load('client'+client);
  const [,wire,tid,slot]=only(log,/RMT_SMOKE_CLIENT_PASS rounds=6 wire=([1-9]\d*) worker=(\d+) owner=([1-5]) actors=5\b/g);
  const player=trace(log,'PropertyReceived','Main',tid);
  assert.equal(player,trace(log,'RpcReceived','Main',tid));
  assert(!wires.has(wire) && player>0 && !clients.some(c=>c.player===player || c.slot===+slot));
  if(client===1) {
    const before=only(log,/RMT_SMOKE_RECONNECT_TRAVEL player=(\d+) wire=(\d+)/g);
    const after=only(log,/RMT_SMOKE_RECONNECT_READY player=(\d+) wire=(\d+)/g);
    const start=only(server,/RMT_SMOKE_RECONNECT_WARMUP player=(\d+)/g);
    const stop=only(server,/RMT_SMOKE_RECONNECT_LOGOUT player=(\d+)/g);
    assert(before.index<after.index && start.index<stop.index);
    assert(start[1]===stop[1] && before[1]===start[1] && after[2]===wire && +after[1]===player);
    retired=+before[1];
    wires.set(before[2],0);
  }
  assert(!wires.has(wire) && player!==retired);
  wires.set(wire,client);
  const sums=[...log.matchAll(/RMT_SMOKE_RECEIVED round=([1-6]) owner=(\d+) actors=5 sum=(\d+)/g)]
    .map(([,round,owner,sum],i)=>{
      assert.equal(+round,i+1);
      assert.equal(owner,slot);
      // Weighted sum of owner and observer values in ARmtProbe::Advance.
      assert.equal(+sum,305500 + 15*(i+1) - 10000*(+slot));
      return +sum;
    });
  assert.equal(sums.length,6);
  clients.push({player,slot:+slot,receiver:+tid,sums});
  const seen=new Set();
  for(const [,kind,target,round] of log.matchAll(/RMT_SMOKE_RPC kind=(\w+) slot=([1-5]) round=([2-6])\b/g)) {
    assert(['multicast','pulse',target===slot?'owner':'observer'].includes(kind));
    rpcs[kind]++;
    seen.add([kind,target,round].join('/'));
  }
  assert.equal(seen.size,75);
  for(const key of ['GlobalRound','PersonalRound']) {
    const updates=[...log.matchAll(new RegExp(`RMT_SMOKE_VARIABLE key=${key} slot=${slot} round=([2-6])\\b`,'g'))];
    assert.equal(updates.map(m=>m[1]).join(''),'23456');
  }
}
assert.equal(Object.values(rpcs).reduce((a,b)=>a+b),375);
const players = new Set();
for(const name of ['ObjPlayer_Tier1','ObjPlayer_Tier2','ObjPlayer_Tier3','ObjPlayer_TierMax','Main','RPCs','Profile','Variables']) {
  const event = ({Main:'PropertySent',Variables:'VariablesQueued',RPCs:'RpcQueued',Profile:'RpcProfiled'})[name] || 'PropertyQueued';
  const player = trace(server,event,name,threads[name]);
  assert(name==='Profile'?player===0:clients.some(c=>c.player===player));
  if(name.startsWith('ObjPlayer')) players.add(player);
}
assert.equal(players.size,4);
for(const ev of ['RpcSent','RpcReceived']) {
  const player=trace(server,ev,'Main',threads.Main);
  assert(clients.some(c=>c.player===player));
}
const order=[];
for(const [,player,wire,round,slot] of server.matchAll(/RMT_SMOKE_REPORT player=(\d+) wire=(\d+) round=(\d+) owner=(\d+)/g)) {
  const index=wires.get(wire);
  const c=clients[index-1];
  assert(c && +slot===c.slot && +player===c.player && +round===1+Math.floor(order.length/5));
  order.push(index);
}
assert.equal(order.length,30);
for(let i=0;i<30;i+=5) assert.equal(new Set(order.slice(i,i+5)).size,5);
const fixture={retired,threads,clients,order,rpcs};
fs.writeFileSync(path.join(__dirname,'Replay.json'),JSON.stringify(fixture,null,2)+'\n');

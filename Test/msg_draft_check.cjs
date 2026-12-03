'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs'), vm = require('node:vm');
// Pure VM fixture: no network, browser, service, or application database.
const path = require('node:path');
const web = process.env.SUDA_MSG_DRAFT_WEB || path.resolve(__dirname, '..', 'Web');
const source = fs.readFileSync(path.join(web, 'static/history.js'), 'utf8');
const markup = fs.readFileSync(path.join(web, 'templates/history.mustache'), 'utf8');
const first = source.slice(0, source.indexOf('// Shared live roster contract')).replace(/\}\)\(\);\s*$/, `globalThis.test = {parseComposer, validNick, validSend, recoverText, draftKey, bindDestination: typeof bindDestination === 'undefined' ? null : bindDestination, ensurePeer: typeof ensurePeer === 'undefined' ? null : ensurePeer, settle, lookupPending, applyConversation,
get pending() {return pending;}, get revision() {return revision;}};})();`);
class Element {
 constructor() {this.clientTop=0;this.clientLeft=0;this.clientWidth=1000;this.scrollTop=0; this.scrollHeight=20; this.clientHeight=20; this.dataset={}; this.children=[]; this.events={}; this.value=''; this.hidden=false; this.textContent=''; this.isConnected=true;}
 addEventListener(name, fn) {(this.events[name] ||= []).push(fn);}
 async fire(name) {for (const fn of this.events[name] || []) await fn({preventDefault(){}});}
 closest() {return null;}
 get cells() {return this.children;}
 querySelectorAll() {return [];}
 querySelector() {return new Element();}
 append(...items) {for (const item of items) item.parentElement=this; this.children.push(...items);}
 remove() {if (this.parentElement) this.parentElement.children=this.parentElement.children.filter(item=>item!==this); this.parentElement=null;}
 prepend(...items) {this.children.unshift(...items);}
 replaceChildren(...items) {this.children=items;}
 setAttribute() {} removeAttribute() {} focus() {}
 getBoundingClientRect() {return {top:0,bottom:20,left:0,right:1000};}
 get lastElementChild() {return this.children.at(-1);}
}
function fixture({kind='peer', id='42', storage=new Map(), request=async()=>{}, account='owner', server='net'}={}) {
 const nodes = new Map(), events={}, windows={}, calls=[], navigations=[];
 for(const name of ['composer','draft','send','send-status','send-availability','channel-feedback','history-messages','history-log','live-status','new-messages','check-submission','sign-out','channel-list','history-attempts','recover-attempt','pending-destination','peer-query','peer-open','peer-query-status']) nodes.set(name,new Element());
 for (const id of ['pending-destination','peer-query','peer-open','peer-query-status']) if (!markup.includes('id="' + id + '"')) nodes.delete(id);
 if(kind==='channel') for(const name of ['collection','channel-topic','collection-gaps','collection-status','membership-status','topic-status','topic-text','collection-interruptions']) nodes.set(name,new Element());
 const form=nodes.get('composer'); form.dataset={account,server,kind,target:kind==='peer'?'Peer':'#room',latest:'/history?conversation='+id}; form.elements={conversation:{value:id}};
 nodes.get('history-messages').dataset={cursor:'0',revision:'0',earlier:'false'}; nodes.get('history-messages').tBodies=[new Element()];
 nodes.get('channel-list').dataset.unreadScope='scope'; if (nodes.has('peer-query')) nodes.get('peer-query').elements={nickname:{value:'Peer'}};
 const document={getElementById:id=>nodes.get(id)||null,querySelectorAll:()=>[],visibilityState:'visible',documentElement:{scrollHeight:0},body:new Element(),elementFromPoint:()=>null,
 addEventListener:(name,fn)=>(events[name]||=[]).push(fn),dispatchEvent:event=>{for(const fn of events[event.type]||[])fn(event);},createElement:()=>new Element(),createTextNode:text=>({textContent:text})};
 const window={innerHeight:800,innerWidth:1000,scrollY:0,scrollTo(){},scrollBy(){},addEventListener:(name,fn)=>(windows[name]||=[]).push(fn),location:{hash:'',assign:url=>navigations.push(url)},
 SudaLive:{epoch:'epoch',subscribe(type,params,apply,position){calls.push({op:type+'.open',params,position});},request:async(op,params,onDispatched)=>{calls.push({op,params}); onDispatched?.(); return request(op,params);}}};
 const timers=[];
 const context={window,document,sessionStorage:{getItem:key=>storage.get(key)||null,setItem:(key,value)=>storage.set(key,value)},console,TextEncoder,URLSearchParams,crypto:require('node:crypto').webcrypto,getComputedStyle:()=>({overflowX:'visible',overflowY:'visible'}),ResizeObserver:class {observe(){}},
 CustomEvent:class{constructor(type,params){this.type=type;this.detail=params?.detail;}},setTimeout:fn=>(timers.push(fn),timers.length),clearTimeout(){},requestAnimationFrame:()=>0,cancelAnimationFrame(){}};
 vm.runInNewContext(first, context);
 const emit=(name,detail)=>document.dispatchEvent({type:'sudagureum:'+name,detail});
 const state={send:{available:true,feedback:''},submissions:{changes:[]}};
 if(kind==='channel') Object.assign(state,{topic:{text:null,state:'unknown',revision:'0'},collection:{state:'collecting',gaps:[]},membership:{state:'joined',reason:''}});
 emit('conversation-scope',{server,conversation:id,generation:'view'});
 context.test.applyConversation({server,conversation:id,kind,generation:'view',entries:[],state,position:{epoch:'epoch',message:'0'},more:false});
 emit('account',{epoch:'epoch',state:{servers:[{key:server,connection:{state:'connected'}}]}});
 return {context,test:context.test,nodes,storage,calls,navigations,emit,windows,timers,async input(text){nodes.get('draft').value=text;await nodes.get('draft').fire('input');},submit:()=>form.fire('submit')};
}

const peer = {server:'net',conversation:'77',kind:'peer',target:'Peer'};
const tick = () => new Promise(resolve => setImmediate(resolve));
const saved = (f, kind='peer', id='77') => JSON.parse(f.storage.get(f.test.draftKey('net',kind,id)));
const seed = (f, draft, revision=8) => f.storage.set(f.test.draftKey('net','peer','77'), JSON.stringify({draft,revision,pending:null,lastAttempt:null}));
const result = (attempt, state='sent') => ({server:'net',conversation:'77',id:attempt.id,state,text:attempt.payload});
let assertions=0;
const equal = (actual, expected) => {assert.equal(actual, expected);++assertions;};
const ok = actual => {assert.ok(actual);++assertions;};
// Reserve both views, but simulate a transport loss before the server receives the send.
async function reserve(draft='peer draft stays') {
 const f=fixture({kind:'channel',id:'4',request:async(op,p)=>{
  if(op==='peer.ensure')return peer;
  if(op==='submission.send')throw new Error('not transmitted');
  return {...result({...p,payload:'absent body'}),state:'pending'};
 }});
 seed(f,draft);await f.input('/msg Peer absent body');await f.submit();await tick();
 await f.input('newer source draft');const attempt=f.test.pending;
 f.windows.pagehide.forEach(fn=>fn());return {f,attempt};
}
const viewIdentity = view => view==='source'?{kind:'channel',id:'4'}:{kind:'peer',id:'77'};
const lookupFailure = code => Promise.reject(Object.assign(new Error(code||'connection lost'),code?{code}:{}));
const cases = {
 async absent() {
  const views=process.env.SUDA_MSG_DRAFT_VIEW?[process.env.SUDA_MSG_DRAFT_VIEW]:['source','destination'];
  for(const view of views) {
   for(const body of ['absent body','different peer draft']) {
    const {f,attempt}=await reserve(body);let release;
    const request=async(op,p)=>{
     if(op==='submission.get')return lookupFailure('submission_not_found');
     if(op==='peer.ensure')return peer;
     return await new Promise(resolve=>release=()=>resolve(result({...p,payload:p.text})));
    };
    const recovered=fixture({...viewIdentity(view),storage:f.storage,request});await tick();
    equal(recovered.test.pending,null);equal(recovered.nodes.get('send').disabled,false);
    equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
    equal(saved(f).draft,body);equal(saved(f,'channel','4').draft,'newer source draft');
    equal(saved(f).lastAttempt.id,attempt.id);equal(saved(f,'channel','4').lastAttempt.id,attempt.id);
    equal(recovered.calls.filter(c=>c.op==='submission.send'||c.op==='peer.ensure').length,0);
    // Returning to the source after destination recovery must not need another lookup.
    const source=view==='source'?recovered:fixture({kind:'channel',id:'4',storage:f.storage,request});
    if(view==='destination') {equal(source.test.pending,null);equal(source.calls.filter(c=>c.op==='submission.get').length,0);}
    for(const body of ['next one','next two']) {
     await source.input('/msg Peer '+body);const sending=source.submit();await tick();
     ok(source.test.pending);ok(source.test.pending.id!==attempt.id);
     await source.input('retained source '+body);release();await sending;
     equal(source.test.pending,null);equal(saved(f).pending,null);
     equal(source.nodes.get('draft').value,'retained source '+body);
    }
    equal(source.calls.filter(c=>c.op==='submission.send').length,2);
    equal(source.navigations.length,0);
   }
  }
 },
 async terminalViews() {
  for(const view of ['source','destination'])for(const state of ['sent','failed','unknown']) {
   const {f,attempt}=await reserve('equal body');
   const recovered=fixture({...viewIdentity(view),storage:f.storage,request:async()=>result(attempt,state)});await tick();
   equal(recovered.test.pending,null);equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
   equal(saved(f).draft,'equal body');equal(saved(f,'channel','4').draft,'newer source draft');
   equal(recovered.calls.filter(c=>c.op==='submission.send').length,0);
  }
 },
 async absentNewer() {
  for(const view of ['source','destination'])for(const changed of ['id','conversation','server']) {
   const {f,attempt}=await reserve();
   const kind=view==='source'?'peer':'channel',id=view==='source'?'77':'4';
   const key=f.test.draftKey('net',kind,id),record=JSON.parse(f.storage.get(key));
   record.pending[changed]='newer-'+changed;record.draft='newer linked draft';record.revision=30;
   const serialized=JSON.stringify(record);f.storage.set(key,serialized);
   const recovered=fixture({...viewIdentity(view),storage:f.storage,request:async()=>lookupFailure('submission_not_found')});await tick();
   equal(recovered.test.pending,null);equal(f.storage.get(key),serialized);
   equal(recovered.calls.filter(c=>c.op==='submission.send').length,0);
  }
 },
 async unavailable() {
  for(const view of ['source','destination'])for(const code of ['unavailable',undefined]) {
   const {f,attempt}=await reserve();
   const recovered=fixture({...viewIdentity(view),storage:f.storage,request:async()=>lookupFailure(code)});await tick();
   await recovered.test.lookupPending();await recovered.test.lookupPending();
   equal(recovered.test.pending.id,attempt.id);equal(saved(f).pending.id,attempt.id);
   equal(saved(f,'channel','4').pending.id,attempt.id);
   equal(saved(f).draft,'peer draft stays');equal(saved(f,'channel','4').draft,'newer source draft');
   equal(recovered.nodes.get('send').disabled,true);
   const check = view === 'source' ? recovered.nodes.get('check-submission') :
    recovered.nodes.get('history-attempts').children[0].cells[2].children.find(node => node.dataset.checkId === attempt.id);
   equal(check.hidden,false);
   equal(recovered.calls.filter(c=>c.op==='submission.send'||c.op==='peer.ensure').length,0);
   // Once an explicit retry confirms absence, the same bindings may safely release.
   recovered.context.window.SudaLive.request=async()=>lookupFailure('submission_not_found');
   await recovered.test.lookupPending();
   equal(recovered.test.pending,null);equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
  }
 },
 async absentTransition() {
  for(const view of ['source','destination']) {
   const {f,attempt}=await reserve();let rejectLookup;
   const identity=viewIdentity(view);
   const recovered=fixture({...identity,storage:f.storage,request:async()=>await new Promise((resolve,reject)=>rejectLookup=reject)});
   recovered.emit('conversation-scope',{server:'net',conversation:identity.id,generation:'new-selection'});
   recovered.test.applyConversation({server:'net',conversation:identity.id,kind:identity.kind,generation:'new-selection',
    entries:[],state:{send:{available:true,feedback:''},submissions:{changes:[]},topic:{text:null,state:'unknown',revision:'0'},
     collection:{state:'collecting',gaps:[]},membership:{state:'joined',reason:''}},position:{epoch:'epoch',message:'0'},more:false});
   rejectLookup(Object.assign(new Error('absent on old selection'),{code:'submission_not_found'}));await tick();
   equal(recovered.test.pending.id,attempt.id);equal(saved(f).pending.id,attempt.id);
   equal(saved(f,'channel','4').pending.id,attempt.id);
   const retry=recovered.timers.at(-1)();
   rejectLookup(Object.assign(new Error('absent on accepted selection'),{code:'submission_not_found'}));await retry;await tick();
   equal(recovered.test.pending,null);equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
   equal(recovered.calls.filter(c=>c.op==='submission.send').length,0);
  }
 },
 async equal() {
  for (const payload of ['hello','/query Other']) {
   const text=payload.startsWith('/')?'/'+payload:payload;
   const f=fixture({kind:'channel',id:'4',request:async(op)=>{
    if(op==='peer.ensure')return peer;
    if(op==='submission.send')throw new Error('lost response');
    return {server:'net',conversation:'77',id:f.test.pending.id,state:'pending'};
   }});
   seed(f,text);await f.input('/msg Peer '+payload);await f.submit();await tick();
   const attempt=f.test.pending;
   equal(saved(f).draft,text);
   // Opening the destination recovers the held result; equal draft text remains owned by its user.
   f.windows.pagehide.forEach(fn=>fn());
   const destination=fixture({id:'77',storage:f.storage,request:async(op,p)=>result({...attempt,id:p.id})});
   await tick();
   equal(destination.nodes.get('draft').value,text);
   equal(saved(f).draft,text);equal(saved(f).pending,null);
   equal(saved(f,'channel','4').pending,null);
   equal(saved(f,'channel','4').draft,'');
   equal(destination.calls.filter(c=>c.op==='submission.send').length,0);
   equal(f.calls.filter(c=>c.op==='submission.send').length,1);
  }
 },
 async consecutive() {
  let rejectSend, resolveLookup, resolveSecond, nextParams;
  const f=fixture({kind:'channel',id:'4',request:async(op,p)=>{
   if(op==='peer.ensure')return peer;
   if(op==='submission.get')return await new Promise(resolve=>resolveLookup=()=>resolve(result({...p,payload:'first'})));
   if(op==='submission.send') {
    if(!rejectSend)return await new Promise((resolve,reject)=>rejectSend=reject);
    nextParams=p;return await new Promise(resolve=>resolveSecond=()=>resolve(result({...p,payload:p.text})));
   }
  }});
  seed(f,'peer draft stays');await f.input('/msg Peer first');const first=f.submit();await tick();
  const firstId=f.test.pending.id;await f.input('newer source');rejectSend(new Error('lost response'));await first;await tick();
  ok(resolveLookup);resolveLookup();await tick();
  equal(f.test.pending,null);equal(f.nodes.get('send').disabled,false);
  equal(f.nodes.get('draft').value,'newer source');equal(f.navigations.length,0);
  equal(saved(f).pending,null);equal(saved(f).draft,'peer draft stays');
  await f.input('/msg Peer second');const second=f.submit();await tick();
  ok(nextParams);ok(nextParams.id!==firstId);equal(nextParams.conversation,'77');
  await f.input('newer second source');resolveSecond();await second;
  equal(f.test.pending,null);equal(saved(f).pending,null);
  equal(f.nodes.get('draft').value,'newer second source');equal(saved(f).draft,'peer draft stays');
  equal(f.calls.filter(c=>c.op==='submission.send').length,2);
  equal(f.calls.filter(c=>c.op==='submission.get').length,1);
  equal(f.navigations.length,0);
 },
 async newer() {
  let resolveSend;
  const f=fixture({kind:'channel',id:'4',request:async(op,p)=>op==='peer.ensure'?peer:
   await new Promise(resolve=>resolveSend=()=>resolve(result({...p,payload:p.text})))});
  seed(f,'old peer draft');await f.input('/msg Peer first');const sending=f.submit();await tick();
  await f.input('newer source');
  const replacement={draft:'new peer draft',revision:20,pending:{...saved(f).pending,id:'newer-id',text:'new peer draft',revision:20},lastAttempt:{id:'older-recovery'}};
  const serialized=JSON.stringify(replacement);
  f.storage.set(f.test.draftKey('net','peer','77'),serialized);
  resolveSend();await sending;
  equal(f.storage.get(f.test.draftKey('net','peer','77')),serialized);
  equal(f.test.pending,null);equal(f.nodes.get('draft').value,'newer source');
  // Opening the old destination must likewise leave a newer source attempt untouched.
  const g=fixture({kind:'channel',id:'4',request:async(op)=>op==='peer.ensure'?peer:Promise.reject(new Error('lost'))});
  seed(g,'existing');await g.input('/msg Peer old');await g.submit();await tick();
  const old=g.test.pending;g.windows.pagehide.forEach(fn=>fn());
  const sourceKey=g.test.draftKey('net','channel','4');
  const newerSource=JSON.stringify({draft:'new source draft',revision:22,pending:{...old,id:'new-source-id'},lastAttempt:null});
  g.storage.set(sourceKey,newerSource);
  const d=fixture({id:'77',storage:g.storage,request:async()=>result(old)});await tick();
  equal(g.storage.get(sourceKey),newerSource);equal(d.test.pending,null);equal(d.nodes.get('draft').value,'existing');
 },
 async created() {
  for (const payload of ['hello','/query Other']) {
   const f=fixture({kind:'channel',id:'4',request:async(op)=>op==='peer.ensure'?peer:Promise.reject(new Error('lost'))});
   await f.input('/msg Peer '+payload);await f.submit();await tick();
   const attempt=f.test.pending;f.windows.pagehide.forEach(fn=>fn());
   equal(saved(f).draft,'');equal(saved(f).pending.text,payload.startsWith('/')?'/'+payload:payload);
   const d=fixture({id:'77',storage:f.storage,request:async()=>result(attempt)});await tick();
   equal(d.nodes.get('draft').value,'');equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
  }
 },
 async edited() {
  const f=fixture({kind:'channel',id:'4',request:async(op)=>op==='peer.ensure'?peer:Promise.reject(new Error('lost'))});
  await f.input('/msg Peer hello');await f.submit();await tick();const attempt=f.test.pending;
  f.windows.pagehide.forEach(fn=>fn());
  let resolveLookup;
  const d=fixture({id:'77',storage:f.storage,request:async()=>await new Promise(resolve=>resolveLookup=resolve)});
  // An edit belongs to the user even if it matches the linked submission text.
  await d.input('changed');await d.input('hello');resolveLookup(result(attempt));await tick();
  equal(d.nodes.get('draft').value,'hello');equal(d.test.pending,null);equal(saved(f,'channel','4').pending,null);
 },
 async outcomes() {
  for(const state of ['failed','unknown']) {
   let release;const f=fixture({kind:'channel',id:'4',request:async(op,p)=>op==='peer.ensure'?peer:
    await new Promise(resolve=>release=()=>resolve(result({...p,payload:p.text},state)))});
   seed(f,'hello');await f.input('/msg Peer hello');const sending=f.submit();await tick();await f.input('newer source');release();await sending;
   equal(saved(f).pending,null);equal(saved(f,'channel','4').pending,null);
   equal(saved(f).draft,'hello');equal(f.nodes.get('draft').value,'newer source');
   equal(saved(f).lastAttempt.id,saved(f,'channel','4').lastAttempt.id);
  }
 },
 async pending() {
  for (const feedback of [false,true]) {
   const f=fixture({kind:'channel',id:'4',request:async(op,p)=>op==='peer.ensure'?peer:
    {...result({...p,payload:p.text},feedback?'sent':'pending'),feedback_pending:feedback}});
   seed(f,'hello');await f.input('/msg Peer hello');await f.submit();await tick();
   ok(f.test.pending);equal(saved(f).pending.id,f.test.pending.id);equal(saved(f).draft,'hello');
  }
 },
 async rejectedStorage() {
  for(const [kind,id] of [['channel','4'],['peer','77']]) {
   const f=fixture({kind:'channel',id:'4',request:async()=>peer});
   const text='/MsG Peer /query Other';
   await f.input(text);
   const key=f.test.draftKey('net',kind,id), write=f.context.sessionStorage.setItem;
   f.context.sessionStorage.setItem=(k,v)=>{if(k===key)throw new Error('quota');return write(k,v);};
   await f.submit();
   equal(f.test.pending,null);equal(f.nodes.get('draft').value,text);
   equal(f.calls.filter(c=>c.op==='submission.send').length,0);
  }
 },
 async storage() {
  let release;const f=fixture({kind:'channel',id:'4',request:async(op,p)=>op==='peer.ensure'?peer:
   await new Promise(resolve=>release=()=>resolve(result({...p,payload:p.text})))});
  seed(f,'hello');await f.input('/msg Peer hello');const sending=f.submit();await tick();await f.input('newer source');
  const attempt=f.test.pending, write=f.context.sessionStorage.setItem;
  f.context.sessionStorage.setItem=(key,value)=>{if(key===f.test.draftKey('net','peer','77'))throw new Error('quota');return write(key,value);};
  release();await sending;await tick();ok(f.test.pending);equal(saved(f).pending.id,attempt.id);
  f.context.sessionStorage.setItem=write;f.test.settle(result(attempt));
  equal(f.test.pending,null);equal(saved(f).pending,null);equal(f.nodes.get('draft').value,'newer source');
 }
};
(async()=>{
 let passed=0;
 for(const [name,run] of Object.entries(cases)) {
  if(process.env.SUDA_MSG_DRAFT_CASE && process.env.SUDA_MSG_DRAFT_CASE!==name)continue;
  await run();++passed;
 }
 console.log(`PASS: ${passed} /msg draft cases, ${assertions} assertions (pure VM, no browser or service)`);
})().catch(error=>{console.error(error);process.exitCode=1;});

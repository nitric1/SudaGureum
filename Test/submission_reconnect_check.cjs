'use strict';
const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm'),path=require('node:path');
const webRoot=path.resolve(process.env.SUDA_RECONNECT_WEB||path.join(__dirname,'../Web'));
const baselineWeb=process.env.SUDA_RECONNECT_BASELINE_WEB;
class Element {
 constructor(){this.clientTop=0;this.clientLeft=0;this.clientWidth=1000;this.scrollTop=0;this.scrollHeight=20;this.clientHeight=20;this.dataset={};this.children=[];this.events={};this.value='';this.textContent='';this.hidden=false;this.disabled=false;}
 addEventListener(name,fn){(this.events[name]||=[]).push(fn);}
 fire(name){for(const fn of this.events[name]||[])fn({preventDefault(){}});}
 closest() {return null;}
 get cells() {return this.children;}
 querySelectorAll(){return [];} querySelector(){return new Element();}
 append(...nodes){for(const node of nodes)node.parentElement=this;this.children.push(...nodes);}
 prepend(...nodes){this.children.unshift(...nodes);}replaceChildren(...nodes){this.children=nodes;}
 remove(){if(this.parentElement)this.parentElement.children=this.parentElement.children.filter(node=>node!==this);this.parentElement=null;}
 get lastElementChild(){return this.children.at(-1);}getBoundingClientRect(){return {top:0,bottom:20,left:0,right:1000};}
 setAttribute(){}removeAttribute(){}focus(){}
}
const tick=async()=>{for(let i=0;i<8;++i)await Promise.resolve();};
function fixture({source='source',kind='channel',draftText,operation='submission.send'}={}){
 const root=path.join(source==='base'?baselineWeb:webRoot,'static')+path.sep,nodes=new Map(),events={},windowEvents={},timers=new Map(),sockets=[],timeline=[];let timerId=0,context;
 const current=kind==='channel'?'4':'77',body=operation==='submission.action'?'waves':kind==='channel'?'channel original body':'peer original body';
 const original=draftText??(operation==='submission.action'?'/me waves':body);
 const attempt={server:'net',conversation:current,kind,target:kind==='channel'?'#send':'Peer',id:'a'.repeat(32),text:original,payload:body,operation,revision:2};
 const wire=[{conversation:current,id:attempt.id,text:body}];
 const storage=new Map([['SudaGureumDraft:0.9:'+JSON.stringify(['owner','net',kind,current]),JSON.stringify({draft:original,pending:attempt,lastAttempt:null,revision:2})]]);
 for(const id of ['composer','draft','send','send-status','send-availability','channel-feedback','history-messages','history-log','live-status','new-messages','check-submission','sign-out','channel-list','history-attempts','recover-attempt','pending-destination','peer-query','peer-open','peer-query-status'])nodes.set(id,new Element());
 if(kind==='channel')for(const id of ['collection','channel-topic','collection-gaps','collection-status','membership-status','topic-status','topic-text','collection-interruptions'])nodes.set(id,new Element());
 const form=nodes.get('composer');form.dataset={account:'owner',server:'net',kind,target:kind==='channel'?'#send':'Peer',latest:'/history?conversation='+current};form.elements={conversation:{value:current}};
 nodes.get('history-messages').dataset={cursor:'10',revision:'42',earlier:'false'};nodes.get('history-messages').tBodies=[new Element()];
 const archived=new Element();archived.dataset.archiveId='10';nodes.get('history-messages').tBodies[0].append(archived);nodes.get('history-messages').querySelectorAll=selector=>selector==='[data-archive-id]'?[archived]:[];nodes.get('channel-list').dataset.unreadScope='account';nodes.get('peer-query').elements={nickname:{value:'Peer'}};
 const document={visibilityState:'visible',documentElement:{scrollHeight:0},body:new Element(),getElementById:id=>nodes.get(id)||null,querySelectorAll:()=>[],createElement:()=>new Element(),createTextNode:text=>({textContent:text}),elementFromPoint:()=>null,
 addEventListener:(name,fn)=>(events[name]||=[]).push(fn),dispatchEvent:event=>{timeline.push({event:event.type,selection:context?.probe?.selection});for(const fn of events[event.type]||[])fn(event);}};
 class Socket {
  static OPEN=1;
  constructor(url){this.url=url;this.readyState=0;this.sent=[];sockets.push(this);}
  send(data){assert.equal(this.readyState,1);const request=JSON.parse(data);if(['submission.send','submission.action'].includes(request.op)){wire.push(request);throw new Error('Reload replayed a saved send');}this.sent.push(request);timeline.push({op:request.op,selection:context?.probe?.selection});}
  open(){this.readyState=1;this.onopen();}
  reply(envelope){this.onmessage({data:JSON.stringify(envelope)});}
  close(){this.readyState=3;if(this.onclose)this.onclose();}
 }
 const window={innerHeight:800,innerWidth:1000,scrollY:0,location:{host:'fixture.invalid',hash:''},scrollTo(){},scrollBy(){},addEventListener:(name,fn)=>(windowEvents[name]||=[]).push(fn)};
 context={window,document,WebSocket:Socket,console,TextEncoder,URLSearchParams,crypto:require('node:crypto').webcrypto,AbortController,fetch:async()=>({status:204}),getComputedStyle:()=>({overflowX:'visible',overflowY:'visible'}),ResizeObserver:class{observe(){}},sessionStorage:{getItem:key=>storage.get(key)||null,setItem:(key,value)=>storage.set(key,value)},
 CustomEvent:class{constructor(type,params){this.type=type;this.detail=params?.detail;}},setTimeout:(fn,delay=0)=>{const id=++timerId;timers.set(id,{fn,delay});return id;},clearTimeout:id=>timers.delete(id),requestAnimationFrame:()=>0,cancelAnimationFrame(){}};
 const live=fs.readFileSync(root+'live.js','utf8'),first=live.indexOf('\n(() => {');
 vm.runInNewContext(live.slice(0,live.indexOf('\n(() => {',first+1)),context);
 window.SudaLive.subscribe('account',{},()=>{});
 const history=fs.readFileSync(root+'history.js','utf8');
 const main=history.slice(0,history.indexOf('// Shared live roster contract')).replace(/\}\)\(\);\s*$/,`globalThis.probe={get pending(){return pending;},get selection(){return selection;},get revision(){return revision;},lookupPending,applyConversation};})();`);
 vm.runInNewContext(main,context);
 const runTimers=async(maxDelay=0)=>{for(const [id,timer]of [...timers])if(timer.delay<=maxDelay){timers.delete(id);timer.fn();}await tick();};
 const batch=(request,extra={})=>{
  const state={send:{available:true,feedback:''},submissions:{revision:'42',changes:[]}};
  if(kind==='channel')Object.assign(state,{controls:{available:false,join:null},topic:{text:null,state:'unknown',revision:'0'},collection:{state:'collecting',gaps:[]},membership:{state:'joined',reason:''}});
  return {server:'net',conversation:current,kind,generation:request.params.generation,mode:'snapshot',history:'after',reset:null,entries:[],more:false,state,position:{server:'net',conversation:current,history_view:request.params.history_view,epoch:'epoch',message:'10',submission:'42',gap:'0',send:'0'},...extra};
 };
 const account=socket=>{const request=socket.sent.find(r=>r.op==='account.open');socket.reply({type:'result',id:request.id,data:{generation:request.params.generation,epoch:'epoch',revision:'1',state:{servers:[{key:'net',connection:{state:'connected'}}]}}});};
 const selected=async(socket,request=socket.sent.find(r=>r.op==='conversation.open'))=>{socket.reply({type:'result',id:request.id,data:batch(request)});await tick();};
 const answer=(socket,request,data={})=>socket.reply({type:'result',id:request.id,data:{server:'net',conversation:current,id:attempt.id,text:operation==='submission.action'?'\x01ACTION waves\x01':body,state:'sent',feedback_pending:false,detail:'',...data}});
 const connect=async()=>{await runTimers(0);const socket=sockets.at(-1);socket.open();account(socket);await selected(socket);const get=socket.sent.find(r=>r.op==='submission.get');if(get){answer(socket,get,{state:'pending'});await tick();}assert.ok(context.probe.pending);return socket;};
 const reconnect=async old=>{old.close();await tick();await runTimers(1500);const socket=sockets.at(-1);assert.notEqual(socket,old);socket.open();return socket;};
 const input=text=>{nodes.get('draft').value=text;nodes.get('draft').fire('input');};
 return{nodes,window,context,attempt,current,kind,storage,wire,timers,timeline,sockets,batch,account,selected,answer,connect,reconnect,runTimers,input};
}
(async()=>{
 let checks=0;const check=value=>{assert.ok(value);++checks;};
 const start=async f=>{await f.runTimers(0);const socket=f.sockets.at(-1);socket.open();return socket;};
 if(baselineWeb){
  const f=fixture({source:'base',kind:'channel'}),socket=await start(f);
  const open=socket.sent.find(request=>request.op==='conversation.open');
  const get=socket.sent.find(request=>request.op==='submission.get');
  assert.ok(get,'Expected the original early lookup');
  assert.equal(open.params.position.submission,'42');
  f.account(socket);await f.selected(socket);f.answer(socket,get);await tick();
  assert.ok(f.context.probe.pending&&f.nodes.get('send').disabled,'Original channel reload should remain stranded');
  assert.equal(f.wire.length,1);
  console.log('REPRODUCED: current-schema channel reload at an already-settled initial revision strands Send without another batch');
 }
 for(const kind of ['channel','peer'])for(const newer of [false,true]){
  const f=fixture({kind}),socket=await start(f),open=socket.sent.find(request=>request.op==='conversation.open');
  check(open.params.position.submission==='42');check(open.params.position.message==='10');
  check(f.nodes.get('history-messages').tBodies[0].children.length===1);
  check(f.context.probe.selection===null);check(!socket.sent.some(request=>request.op==='submission.get'));
  const wrong=f.batch(open,{generation:'retired-view'});socket.reply({type:'event',event:'conversation.batch',data:wrong});await tick();
  check(f.context.probe.selection===null);check(!socket.sent.some(request=>request.op==='submission.get'));
  if(newer)f.input('newer '+kind+' draft');f.account(socket);
  const snapshot=f.batch(open);check(snapshot.position.submission==='42'&&snapshot.state.submissions.changes.length===0);
  socket.reply({type:'result',id:open.id,data:snapshot});await tick();
  const request=socket.sent.find(request=>request.op==='submission.get');
  check(request.params.conversation===f.current&&request.params.id===f.attempt.id);
  check(f.timeline.filter(item=>item.op==='submission.get').at(-1).selection===open.params.generation);
  check(!!f.context.probe.pending); // No later submission delta is allowed to resolve the saved send.
  f.answer(socket,request);await tick();
  check(f.context.probe.pending===null);check(!f.nodes.get('send').disabled);
  check(f.nodes.get('draft').value===(newer?'newer '+kind+' draft':''));
  check(f.nodes.get('history-messages').tBodies[0].children.length===1);
  check(f.wire.length===1&&f.wire[0].conversation===f.current);
  check(!socket.sent.some(request=>request.op==='submission.send'||request.op==='submission.action'));
 }
 // The same shared recovery must retry a response discarded during a newer accepted generation.
 for(const kind of ['channel','peer']){
  const f=fixture({kind}),socket=await start(f);f.account(socket);await f.selected(socket);
  const stale=socket.sent.find(request=>request.op==='submission.get');f.input('newer generation '+kind);
  f.window.SudaLive.subscribe('conversation',{server:'net',conversation:f.current},f.context.probe.applyConversation);
  const replacement=socket.sent.filter(request=>request.op==='conversation.open').at(-1);await f.selected(socket,replacement);
  f.answer(socket,stale);await tick();check(!!f.context.probe.pending);await f.runTimers(0);
  const requests=socket.sent.filter(request=>request.op==='submission.get');check(requests.length===2);check(requests[1].params.conversation===f.current);
  f.answer(socket,requests[1]);await tick();check(!f.nodes.get('send').disabled);check(f.nodes.get('draft').value==='newer generation '+kind);check(f.wire.length===1);
 }
 // Wrong destination cannot release or clear a current channel/peer draft; scoped retry may recover it.
 for(const kind of ['channel','peer']){
  const f=fixture({kind}),socket=await start(f);f.account(socket);await f.selected(socket);f.input('newer identity '+kind);
  const request=socket.sent.find(request=>request.op==='submission.get');f.answer(socket,request,{conversation:kind==='channel'?'77':'4'});await tick();
  check(!!f.context.probe.pending);check(f.nodes.get('draft').value==='newer identity '+kind);await f.runTimers(1500);
  const retry=socket.sent.filter(request=>request.op==='submission.get').at(-1);check(retry.id!==request.id&&retry.params.conversation===f.current);
  f.answer(socket,retry);await tick();check(f.context.probe.pending===null);check(!f.nodes.get('send').disabled);check(f.wire.length===1);
 }
 console.log('PASS: '+checks+' shared channel/peer initial-revision reload assertions; one seeded wire write, no retransmit, no browser/service');
})().catch(error=>{console.error(error);process.exitCode=1;});

'use strict';
const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm'),path=require('node:path');
const webRoot=path.resolve(__dirname,'../Web');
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
 const current=kind==='channel'?'4':'77',body=operation==='submission.action'?'waves':'private body';
 const original=draftText??(kind==='channel'?'/msg Peer private body':operation==='submission.action'?'/me waves':body);
 const attempt={server:'net',conversation:'77',kind:'peer',target:'Peer',id:'a'.repeat(32),text:original,payload:body,operation,revision:2};
 const storage=new Map([['SudaGureumDraft:0.9:'+JSON.stringify(['owner','net',kind,current]),JSON.stringify({draft:original,pending:attempt,lastAttempt:null,revision:2})]]);
 for(const id of ['composer','draft','send','send-status','send-availability','channel-feedback','history-messages','history-log','live-status','new-messages','check-submission','sign-out','channel-list','history-attempts','recover-attempt','pending-destination','peer-query','peer-open','peer-query-status'])nodes.set(id,new Element());
 if(kind==='channel')for(const id of ['collection','channel-topic','collection-gaps','collection-status','membership-status','topic-status','topic-text','collection-interruptions'])nodes.set(id,new Element());
 const form=nodes.get('composer');form.dataset={account:'owner',server:'net',kind,target:kind==='channel'?'#send':'Peer',latest:'/history?conversation='+current};form.elements={conversation:{value:current}};
 nodes.get('history-messages').dataset={cursor:'0',revision:'0',earlier:'false'};nodes.get('history-messages').tBodies=[new Element()];nodes.get('channel-list').dataset.unreadScope='account';nodes.get('peer-query').elements={nickname:{value:'Peer'}};
 const document={visibilityState:'visible',documentElement:{scrollHeight:0},body:new Element(),getElementById:id=>nodes.get(id)||null,querySelectorAll:()=>[],createElement:()=>new Element(),createTextNode:text=>({textContent:text}),elementFromPoint:()=>null,
 addEventListener:(name,fn)=>(events[name]||=[]).push(fn),dispatchEvent:event=>{timeline.push({event:event.type,selection:context?.probe?.selection});for(const fn of events[event.type]||[])fn(event);}};
 class Socket {
  static OPEN=1;
  constructor(url){this.url=url;this.readyState=0;this.sent=[];sockets.push(this);}
  send(data){assert.equal(this.readyState,1);const request=JSON.parse(data);assert.ok(!['submission.send','submission.action'].includes(request.op),'Recovery attempted an automatic send');this.sent.push(request);timeline.push({op:request.op,selection:context?.probe?.selection});}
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
  const state={send:{available:true,feedback:''},submissions:{changes:[]}};
  if(kind==='channel')Object.assign(state,{controls:{available:false,join:null},topic:{text:null,state:'unknown',revision:'0'},collection:{state:'collecting',gaps:[]},membership:{state:'joined',reason:''}});
  return {server:'net',conversation:current,kind,generation:request.params.generation,mode:'snapshot',history:'recent',reset:null,entries:[],more:false,state,position:{server:'net',conversation:current,history_view:request.params.history_view,epoch:'epoch',message:'0',submission:'0',gap:'0',send:'0'},...extra};
 };
 const account=socket=>{const request=socket.sent.find(r=>r.op==='account.open');socket.reply({type:'result',id:request.id,data:{generation:request.params.generation,epoch:'epoch',revision:'1',state:{servers:[{key:'net',connection:{state:'connected'}}]}}});};
 const selected=async(socket,request=socket.sent.find(r=>r.op==='conversation.open'))=>{socket.reply({type:'result',id:request.id,data:batch(request)});await tick();};
 const answer=(socket,request,data={})=>socket.reply({type:'result',id:request.id,data:{server:'net',conversation:'77',id:attempt.id,text:operation==='submission.action'?'\x01ACTION waves\x01':'private body',state:'sent',feedback_pending:false,detail:'',...data}});
 const connect=async()=>{await runTimers(0);const socket=sockets.at(-1);socket.open();account(socket);await selected(socket);const get=socket.sent.find(r=>r.op==='submission.get');if(get){answer(socket,get,{state:'pending'});await tick();}assert.ok(context.probe.pending);return socket;};
 const reconnect=async old=>{old.close();await tick();await runTimers(1500);const socket=sockets.at(-1);assert.notEqual(socket,old);socket.open();return socket;};
 const input=text=>{nodes.get('draft').value=text;nodes.get('draft').fire('input');};
 return{nodes,window,context,attempt,current,kind,storage,timers,timeline,sockets,batch,account,selected,answer,connect,reconnect,runTimers,input};
}
(async()=>{
 let checks=0;const check=v=>{assert.ok(v);checks++;};
 const baselineCases=[];
 if(baselineWeb){
 // Reproduce the reported failure using unchanged live.js and history.js, not a fabricated ordering.
 const old=fixture({source:'base'});const a=await old.connect();const b=await old.reconnect(a);
 const oldGet=b.sent.find(r=>r.op==='submission.get');check(!!oldGet);check(old.context.probe.selection===null);
 old.account(b);await old.selected(b);old.answer(b,oldGet);await tick();check(!!old.context.probe.pending);check(old.nodes.get('send').disabled);
 console.log('REPRODUCED: original connected-before-open lookup response is discarded and source composer remains blocked');
 baselineCases.push(old);
 }
 // The real transport sends open then connected. Patched recovery waits for the accepted open result.
 for(const newer of [false,true]){
  const f=fixture();const first=await f.connect();const socket=await f.reconnect(first);
  check(f.context.probe.selection===null);check(!socket.sent.some(r=>r.op==='submission.get'));
  const open=socket.sent.find(r=>r.op==='conversation.open');
  socket.reply({type:'event',event:'conversation.batch',data:f.batch(open,{generation:'wrong-generation'})});await tick();
  check(f.context.probe.selection===null);check(!socket.sent.some(r=>r.op==='submission.get'));
  if(newer)f.input('newer source draft');f.account(socket);await f.selected(socket,open);
  const request=socket.sent.find(r=>r.op==='submission.get');check(request.params.conversation==='77');
  check(f.timeline.filter(item=>item.op==='submission.get').at(-1).selection===open.params.generation);
  f.answer(socket,request);await tick();check(f.context.probe.pending===null);check(!f.nodes.get('send').disabled);
  check(f.nodes.get('draft').value===(newer?'newer source draft':''));check(!socket.sent.some(r=>['submission.send','submission.action'].includes(r.op)));
 }
 // A valid selection replacement while a get is in flight must retry its discarded result.
 for(const error of [false,true]){
  const f=fixture();const first=await f.connect();const socket=await f.reconnect(first);f.account(socket);await f.selected(socket);
  const stale=socket.sent.find(r=>r.op==='submission.get');f.input('newer during transition');
  f.window.SudaLive.subscribe('conversation',{server:'net',conversation:f.current},f.context.probe.applyConversation);
  const replacement=socket.sent.filter(r=>r.op==='conversation.open').at(-1);await f.selected(socket,replacement);
  check(socket.sent.filter(r=>r.op==='submission.get').length===1);
  if(error)socket.reply({type:'error',id:stale.id,error:{code:'submission_not_found'}});else f.answer(socket,stale);
  await tick();check(!!f.context.probe.pending);check(f.nodes.get('draft').value==='newer during transition');await f.runTimers(0);
  const gets=socket.sent.filter(r=>r.op==='submission.get');check(gets.length===2);check(gets[1].params.id===f.attempt.id&&gets[1].params.conversation==='77');
  f.answer(socket,gets[1]);await tick();check(f.context.probe.pending===null);check(!f.nodes.get('send').disabled);check(f.nodes.get('draft').value==='newer during transition');
 }
 // A wrong server/destination/attempt cannot settle or expose a peer result to the source view.
 for(const wrong of [{server:'other'},{conversation:'88'},{id:'b'.repeat(32)}]){
  const f=fixture();const first=await f.connect();const socket=await f.reconnect(first);f.account(socket);await f.selected(socket);f.input('newer identity guard');
  const get=socket.sent.find(r=>r.op==='submission.get');f.answer(socket,get,wrong);await tick();check(!!f.context.probe.pending);check(f.nodes.get('draft').value==='newer identity guard');
  await f.runTimers(1500);const again=socket.sent.filter(r=>r.op==='submission.get').at(-1);check(again.id!==get.id);f.answer(socket,again);await tick();
  check(f.context.probe.pending===null);check(!f.nodes.get('send').disabled);check(f.nodes.get('history-messages').tBodies[0].children.length===0);
 }
 // Bounded retries for malformed or pending peer results end at an explicit result check.
 for(const result of [{conversation:'88'},{state:'pending'}]){
  const f=fixture();const first=await f.connect();const socket=await f.reconnect(first);f.account(socket);await f.selected(socket);
  for(let i=0;i<3;i++){const get=socket.sent.filter(r=>r.op==='submission.get').at(-1);f.answer(socket,get,result);await tick();if(i<2)await f.runTimers(3000);}
  check(!f.nodes.get('check-submission').hidden);const count=socket.sent.filter(r=>r.op==='submission.get').length;await f.runTimers(3000);check(socket.sent.filter(r=>r.op==='submission.get').length===count);
  f.nodes.get('check-submission').onclick();await tick();const get=socket.sent.filter(r=>r.op==='submission.get').at(-1);f.answer(socket,get);await tick();check(f.context.probe.pending===null);
 }
 // Normal peer history recovery and ACTION draft retention use the same scheduler.
 for(const state of ['sent','unknown']){
  const f=fixture({kind:'peer',operation:'submission.action'});const first=await f.connect();const socket=await f.reconnect(first);f.account(socket);await f.selected(socket);
  const get=socket.sent.find(r=>r.op==='submission.get');check(get.params.conversation==='77');f.answer(socket,get,{state});await tick();
  check(f.context.probe.pending===null);check(f.nodes.get('draft').value===(state==='sent'?'':'/me waves'));check(!socket.sent.some(r=>r.op==='submission.send'||r.op==='submission.action'));
 }
 for(const f of baselineCases)check(!f.sockets.some(s=>s.sent.some(r=>r.op==='submission.send'||r.op==='submission.action')));
 console.log('PASS: '+checks+' actual-transport-order recovery assertions; no real WebSocket/browser/service');
})().catch(error=>{console.error(error);process.exitCode=1;});

'use strict';
// Exercise real live.js generation filtering and composer entry points on one test-only WSS session.
const assert=require('node:assert/strict'),fs=require('node:fs'),path=require('node:path'),vm=require('node:vm');
const web=process.env.SUDA_READINESS_WEB||path.join(__dirname,'../Web');
class Element {
 constructor(){this.dataset={};this.children=[];this.events={};this.value='';this.textContent='';this.hidden=false;this.disabled=false;this.scrollHeight=20;this.scrollTop=0;this.clientHeight=20;this.clientWidth=1000;this.clientTop=0;this.clientLeft=0;}
 addEventListener(name,fn){(this.events[name]||=[]).push(fn);}
 async fire(name,event={}){for(const fn of this.events[name]||[])await fn({preventDefault(){},...event});}
 contains(node){return node===this||this.children.some(child=>child.contains?.(node));}
 querySelectorAll(){return [];}querySelector(){return new Element();}closest(){return null;}
 append(...nodes){for(const node of nodes)node.parentElement=this;this.children.push(...nodes);}
 prepend(...nodes){this.children.unshift(...nodes);}replaceChildren(...nodes){this.children=nodes;}
 remove(){if(this.parentElement)this.parentElement.children=this.parentElement.children.filter(node=>node!==this);this.parentElement=null;}
 getBoundingClientRect(){return {top:0,bottom:20,left:0,right:1000};}get cells(){return this.children;}
 get lastElementChild(){return this.children.at(-1);}setAttribute(){}removeAttribute(){}focus(){}
}
const tick=async()=>{for(let i=0;i<8;++i)await Promise.resolve();};
async function fixture(kind,{earlier=false,pending=false}={}){
 const nodes=new Map(),events={},timers=new Map(),sockets=[];let timerId=0;
 for(const id of ['composer','draft','send','send-status','send-availability','channel-feedback','history-messages','history-log','live-status','new-messages','check-submission','sign-out','channel-list','history-attempts','recover-attempt','pending-destination','peer-open'])nodes.set(id,new Element());
 const form=nodes.get('composer'),conversation='9007199254740999',server='net';
 form.dataset={account:'owner',server,kind,target:kind==='channel'?'#room':'Peer',latest:'/history?conversation='+conversation};form.elements={conversation:{value:conversation}};
 nodes.get('history-messages').dataset={cursor:'9007199254741001',revision:'0',earlier:String(earlier)};nodes.get('history-messages').tBodies=[new Element()];
 if(earlier){const row=new Element();row.dataset.archiveId='9007199254741001';nodes.get('history-messages').tBodies[0].append(row);}
 const document={body:new Element(),documentElement:new Element(),visibilityState:'visible',getElementById:id=>nodes.get(id)||null,querySelectorAll:()=>[],createElement:()=>new Element(),createTextNode:text=>({textContent:text}),
  addEventListener:(name,fn)=>(events[name]||=[]).push(fn),dispatchEvent:event=>{for(const fn of events[event.type]||[])fn(event);}};
 class Socket {
  static OPEN=1;
  constructor(){this.readyState=0;this.sent=[];sockets.push(this);}
  send(text){assert.equal(this.readyState,1);this.sent.push(JSON.parse(text));}
  open(){this.readyState=1;this.onopen();}
  reply(envelope){this.onmessage({data:JSON.stringify(envelope)});}
  close(){this.readyState=3;this.onclose?.();}
 }
 const window={innerHeight:800,innerWidth:1000,scrollY:0,location:{host:'fixture.invalid',hash:'',assign(){}},scrollTo(){},scrollBy(){},addEventListener(){}};
 const storage=new Map();
 const key='SudaGureumDraft:0.9:'+JSON.stringify(['owner',server,kind,conversation]);
 if(pending)storage.set(key,JSON.stringify({draft:'newer saved edit',revision:2,pending:{server,conversation,kind,id:'saved-id',text:'old attempt',payload:'old attempt',operation:'submission.send',revision:1}}));
 const context={window,document,console,WebSocket:Socket,TextEncoder,URLSearchParams,AbortController,crypto:require('node:crypto').webcrypto,
  getComputedStyle:()=>({overflowX:'visible',overflowY:'visible'}),ResizeObserver:class{observe(){}},
  sessionStorage:{getItem:key=>storage.get(key)||null,setItem:(key,value)=>storage.set(key,value)},
  CustomEvent:class{constructor(type,params){this.type=type;this.detail=params?.detail;}},setTimeout:(fn,delay=0)=>{const id=++timerId;timers.set(id,{fn,delay});return id;},clearTimeout:id=>timers.delete(id),requestAnimationFrame:fn=>{const id=++timerId;timers.set(id,{fn,delay:0});return id;},cancelAnimationFrame:id=>timers.delete(id),fetch:async()=>({status:204})};
 const live=fs.readFileSync(path.join(web,'static/live.js'),'utf8');
 vm.runInNewContext(live.slice(0,live.indexOf('\n(() => {',live.indexOf('\n(() => {')+1)),context);
 window.SudaLive.subscribe('account',{},()=>{});
 const history=fs.readFileSync(path.join(web,'static/history.js'),'utf8');
 vm.runInNewContext(history.slice(0,history.indexOf('// Shared live roster contract')),context);
 for(const [id,timer]of [...timers])if(timer.delay===0){timers.delete(id);timer.fn();}
 const socket=sockets[0];socket.open();
 const accountRequest=socket.sent.find(request=>request.op==='account.open');
 let accountRevision=0;
 const account=(state,revision=String(++accountRevision))=>socket.reply({type:'event',event:'account.batch',data:{generation:accountRequest.params.generation,epoch:'epoch',revision,state:{servers:[{key:server,connection:{state,diagnostic:''}}]}}});
 const opens=()=>socket.sent.filter(request=>request.op==='conversation.open');
 const batch=(open,{ready=true,join='fresh-join',send='2',membership='joined',snapshot=true}={})=>{
  const data={server,conversation,kind,generation:open.params.generation,mode:snapshot?'snapshot':'live',history:'continued',more:false,entries:[],position:{server,conversation,history_view:open.params.history_view,epoch:'epoch',message:'9007199254741001',submission:'0',gap:'0',send},state:{send:{available:ready,feedback:''},submissions:{changes:[]}}};
  if(kind==='channel')Object.assign(data.state,{membership:{state:membership,reason:''},topic:{text:null},controls:{available:ready,join}});
  return data;
 };
 const deliver=(open,options={})=>{const data=batch(open,options);socket.reply(options.snapshot===false?{type:'event',event:'conversation.batch',data}:{type:'result',id:open.id,data});};
 const input=async text=>{nodes.get('draft').value=text;await nodes.get('draft').fire('input');};
 const sentMutations=()=>socket.sent.filter(request=>['submission.send','submission.action','irc.nick','irc.away','peer.ensure','channel.invite','channel.topic','channel.role','channel.kick'].includes(request.op));
 async function blocked(label){
  const before=sentMutations().length;
  for(const text of ['ordinary','/me waves','//slash','/nick Other','/away gone','/query Peer','/msg Peer private',...(kind==='channel'?['/invite Peer','/topic edited']:[])]){
   await input(text);assert.equal(nodes.get('send').disabled,true,label+': '+text);await nodes.get('composer').fire('submit');
  }
  assert.equal(window.SudaChannelControls.binding,null,label+': old channel join retired');
  if(kind==='channel')await assert.rejects(window.SudaChannelControls.request('channel.invite',{nickname:'Peer'}));
  await assert.rejects(window.SudaPeers.open({nickname:'Peer'}));
  assert.equal(sentMutations().length,before,label+': stale authorization dispatched a command');
  assert.equal(nodes.get('draft').disabled,false,label+': draft must remain editable');
 }
 const flush=async()=>{for(let pass=0;pass<4;++pass){for(const [id,timer]of [...timers])if(timer.delay===0){timers.delete(id);timer.fn();}await tick();}};
 const attachWhois=()=>{
  for(const id of ['members-list','member-whois','whois-status','whois-details'])nodes.set(id,new Element());
  const list=nodes.get('members-list'),button=new Element(),row=new Element();row.dataset.member='current-member';row.append(button);list.append(row);
  button.closest=selector=>selector==='.member-whois'?button:selector==='.member-row'?row:null;
  list.querySelectorAll=selector=>selector==='.member-whois'?[button]:[];
  document.createDocumentFragment=()=>new Element();
  vm.runInNewContext(history.slice(history.indexOf('// WHOIS belongs only'),history.indexOf('// Topic editing uses')),context);
  return {button,click:()=>list.fire('click',{target:button}),refresh:()=>document.dispatchEvent({type:'sudagureum:roster'}),details:nodes.get('whois-details')};
 };
 return {nodes,window,socket,sockets,account,opens,deliver,input,sentMutations,blocked,form,server,conversation,flush,attachWhois};
}
(async()=>{
 let cases=0;
 for(const kind of ['channel','peer'])for(const beforeConnected of [false,true]){
  const f=await fixture(kind),old=f.opens()[0];f.account('connected');f.deliver(old,{join:'old-join',send:'1'});await f.input('draft retained');assert.equal(f.nodes.get('send').disabled,false);
  f.account('waiting_to_retry');const fresh=f.opens().at(-1);
  await f.blocked(kind+' after loss');
  f.deliver(old,{join:'old-join',send:'9',snapshot:false});
  await f.blocked(kind+' delayed old generation');
  if(beforeConnected){
   f.deliver(fresh,{join:'new-join',send:'3'});await f.blocked(kind+' fresh before connected');
   f.account('connecting');await f.blocked(kind+' intermediate account state');
   f.account('connected');
  }else{
   f.account('connecting');f.account('connected');await f.blocked(kind+' account before fresh conversation');
   f.deliver(fresh,{join:'new-join',send:'3'});
  }
  assert.notEqual(fresh.params.generation,old.params.generation);
  assert.equal(fresh.params.position.message,'9007199254741001','Reopen must preserve exact large cursor');
  assert.equal(f.opens().length,2,'Intermediate nonconnected states must not retire fresh deliveries');
  await f.input('draft retained');assert.equal(f.nodes.get('send').disabled,false);
  if(kind==='channel')assert.equal(f.window.SudaChannelControls.binding.join,'new-join');
  f.account('connecting','1');assert.equal(f.opens().length,2,'Old account revision must be rejected by actual live.js');
  f.deliver(old,{join:'old-join',send:'100',snapshot:false});assert.equal(f.nodes.get('send').disabled,false);
  f.deliver(fresh,{join:'old-join',send:'2',snapshot:false});
  if(kind==='channel')assert.equal(f.window.SudaChannelControls.binding.join,'new-join','Regressed position restored old join token');
  assert.equal(f.sentMutations().length,0,'Recovery must not replay draft/commands');
  assert.equal(f.sockets.length,1,'IRC recovery must use the existing WSS session');
  // A renewed fresh unavailable state keeps ordinary messages blocked while valid server commands stay usable.
  f.deliver(fresh,{ready:false,join:null,send:'4',membership:'archived',snapshot:false});
  await f.input('ordinary');assert.equal(f.nodes.get('send').disabled,true);
  await f.input('/nick Other');assert.equal(f.nodes.get('send').disabled,false);
  if(kind==='channel'){await f.input('/invite Peer');assert.equal(f.nodes.get('send').disabled,true);}
  // A second loss invalidates this generation too, including delivery-before-loss reordering.
  f.deliver(fresh,{join:'newer-join',send:'5',snapshot:false});f.account('waiting_to_retry');
  const next=f.opens().at(-1);assert.equal(f.opens().length,3);f.deliver(fresh,{join:'newer-join',send:'6',snapshot:false});
  f.account('connected');await f.blocked(kind+' second loss');f.deliver(next,{join:'last-join',send:'7'});
  await f.input('fresh text');assert.equal(f.nodes.get('send').disabled,false);
  if(kind==='channel'){
   const work=f.window.SudaChannelControls.request('channel.invite',{nickname:'Peer'});await tick();
   const request=f.socket.sent.at(-1);assert.equal(request.op,'channel.invite');assert.equal(request.params.join,'last-join');
   f.socket.reply({type:'result',id:request.id,data:{...request.params,state:'confirmed'}});await work;
  }
  cases++;
 }
 // IRC cleanup can lag the account transition: even a new WSS generation can carry the retired JOIN.
 for(const beforeConnected of [false,true])for(const cleanupBeforeLoss of [false,true]){
  const f=await fixture('channel'),old=f.opens()[0];
  const oldJoin='00000000000000009007199254740992',newJoin='00000000000000009007199254740993';
  assert.equal(Number(oldJoin),Number(newJoin),'Adversarial opaque JOIN strings should collide if incorrectly coerced');
  f.account('connected');f.deliver(old,{join:oldJoin,send:'1'});
  if(cleanupBeforeLoss)f.deliver(old,{ready:false,join:null,send:'2',membership:'joining',snapshot:false});
  f.account('waiting_to_retry');const fresh=f.opens().at(-1);
  if(!beforeConnected)f.account('connected');
  // This ordinary fixture is deliberately reordered, not given a special stale/error shape.
  f.deliver(fresh,{join:oldJoin,send:'3'});
  if(beforeConnected)f.account('connected');
  const member={server:f.server,channel:f.conversation,generation:fresh.params.generation,membership:'9007199254741023',mapping_generation:'0',availability_generation:'1',member:'current-member',nickname:'Peer'};
  f.window.SudaRoster={current:true,snapshot:{...member,state:'ready',case_mapping:'ascii',members:[member]}};
  await f.blocked('new generation still has retired JOIN');
  const before=f.sentMutations().length;
  for(const text of ['/mode +v Peer','/kick Peer reason']){await f.input(text);assert.equal(f.nodes.get('send').disabled,true);await f.nodes.get('composer').fire('submit');}
  for(const op of ['channel.topic','channel.role','channel.invite','channel.kick'])await assert.rejects(f.window.SudaChannelControls.request(op,{membership:member.membership,member:member.member}));
  await assert.rejects(f.window.SudaPeers.open(member));
  assert.equal(f.sentMutations().length,before,'Old JOIN authorized member or command dispatch');
  f.deliver(fresh,{join:newJoin,send:'4',snapshot:false});
  await f.input('genuine new JOIN send');assert.equal(f.nodes.get('send').disabled,false);
  const control=f.window.SudaChannelControls.request('channel.invite',{nickname:'Peer'});await tick();
  const invite=f.socket.sent.at(-1);assert.equal(invite.op,'channel.invite');assert.equal(invite.params.join,newJoin);
  f.socket.reply({type:'result',id:invite.id,data:{...invite.params,state:'confirmed'}});await control;
  const submission=f.nodes.get('composer').fire('submit');await tick();
  const sent=f.sentMutations().at(-1);assert.equal(sent.op,'submission.send','Genuine replacement JOIN failed to reopen ordinary dispatch');
  f.socket.reply({type:'result',id:sent.id,data:{...sent.params,state:'sent',archive_id:null,detail:''}});await submission;
  assert.equal(f.nodes.get('draft').value,'','Confirmed replacement-token send did not settle');
  f.deliver(fresh,{join:oldJoin,send:'5',snapshot:false});await f.blocked('retired JOIN returned after replacement succeeded');
  f.deliver(fresh,{join:newJoin,send:'6',snapshot:false});await f.input('replacement still usable');assert.equal(f.nodes.get('send').disabled,false);
  assert.equal(f.opens().length,2,'Token fencing caused subscription churn');assert.equal(f.sockets.length,1);
  cases++;
 }
 // WHOIS is independent of command/submission busy state, but never of the current JOIN binding.
 {
  const f=await fixture('channel'),old=f.opens()[0];f.account('connected');f.deliver(old,{join:'retired-whois-join',send:'1'});
  const ui=f.attachWhois();f.account('waiting_to_retry');const fresh=f.opens().at(-1);f.account('connected');f.deliver(fresh,{join:'retired-whois-join',send:'2'});
  const member={server:f.server,channel:f.conversation,generation:fresh.params.generation,membership:'9007199254741023',mapping_generation:'0',availability_generation:'1',member:'current-member',nickname:'Peer'};
  f.window.SudaRoster={current:true,snapshot:{...member,state:'ready',members:[member]}};ui.refresh();
  assert.equal(ui.button.disabled,true,'Ready-looking retired JOIN roster enabled WHOIS');
  await ui.click();assert.equal(f.socket.sent.filter(request=>request.op==='members.whois').length,0,'Defensive WHOIS handler dispatched from a retired JOIN');
  f.deliver(fresh,{join:'genuine-whois-join',send:'3',snapshot:false});assert.equal(ui.button.disabled,false,'Genuine new JOIN did not restore WHOIS');
  const replyWhois=async()=>{
   const clicked=ui.click();await tick();const request=f.socket.sent.at(-1);assert.equal(request.op,'members.whois');
   assert.equal(request.params.membership,'9007199254741023');
   f.socket.reply({type:'result',id:request.id,data:{...request.params,whois:{nickname:'Peer',username:'private-current-result'}}});await clicked;
   assert.ok(ui.details.children[0].children.some(node=>node.textContent==='private-current-result'));
  };
  const control=f.window.SudaChannelControls.request('channel.invite',{nickname:'Peer'});await tick();const invite=f.socket.sent.at(-1);
  assert.equal(ui.button.disabled,false,'Moderation busy state disabled eligible WHOIS');await replyWhois();
  f.socket.reply({type:'result',id:invite.id,data:{...invite.params,state:'confirmed'}});await control;
  await f.input('ordinary pending');const sending=f.nodes.get('composer').fire('submit');await tick();const submitted=f.socket.sent.at(-1);assert.equal(submitted.op,'submission.send');
  assert.equal(ui.button.disabled,false,'Pending ordinary submission disabled eligible WHOIS');await replyWhois();
  f.socket.reply({type:'result',id:submitted.id,data:{...submitted.params,state:'sent',archive_id:null,detail:''}});await sending;
  assert.equal(f.socket.sent.filter(request=>request.op==='members.whois').length,2,'WHOIS was retried or lost an explicit current action');cases++;
 }
 for(const kind of ['channel','peer'])for(const earlier of [false,true]){
  const f=await fixture(kind,{earlier,pending:true}),old=f.opens()[0];
  f.account('connected');f.deliver(old,{send:'1'});await tick();
  const initial=f.socket.sent.find(request=>request.op==='submission.get');assert.ok(initial);
  f.account('waiting_to_retry');const fresh=f.opens().at(-1);f.deliver(fresh,{join:'rejoined-pending',send:'2'});f.account('connecting');f.account('connected');
  f.socket.reply({type:'result',id:initial.id,data:{server:f.server,conversation:f.conversation,id:'saved-id',text:'old attempt',state:'sent',detail:''}});
  await f.flush();
  const lookups=f.socket.sent.filter(request=>request.op==='submission.get');assert.equal(lookups.length,2,'Renewed selection must reconcile the pending identity');
  assert.ok(lookups.every(request=>request.params.id==='saved-id'&&request.params.conversation===f.conversation));
  assert.equal(f.nodes.get('send').disabled,true,'Retired lookup result released a pending draft');
  f.socket.reply({type:'result',id:lookups[1].id,data:{server:f.server,conversation:f.conversation,id:'saved-id',text:'old attempt',state:'sent',detail:''}});
  await f.flush();assert.equal(f.nodes.get('draft').value,'newer saved edit');assert.equal(f.nodes.get('send').disabled,false);
  assert.equal(f.sentMutations().length,0,'Pending recovery replayed a send');
  assert.equal(f.socket.sent.filter(request=>request.op==='conversation.read').length,0,'Open/resume acknowledged an older passage');
  assert.equal(f.nodes.get('history-messages').tBodies[0].children.length,earlier?1:0);
  cases++;
 }
 {
  const f=await fixture('channel'),old=f.opens()[0];f.account('connected');f.deliver(old,{join:'old-join'});
  const work=f.window.SudaChannelControls.request('channel.invite',{nickname:'Peer'});await tick();
  const request=f.socket.sent.at(-1);assert.equal(request.params.join,'old-join');await f.input('newer edit');
  f.account('waiting_to_retry');const fresh=f.opens().at(-1);f.deliver(fresh,{join:'new-join',send:'3'});f.account('connected');
  assert.equal(f.nodes.get('send').disabled,true,'An in-flight command must retain its busy gate');
  assert.match(f.nodes.get('send-status').textContent,/Command unconfirmed/);
  f.socket.reply({type:'result',id:request.id,data:{...request.params,state:'confirmed'}});
  assert.equal(await work,null,'Retired command result was applied to a new join');
  assert.equal(f.nodes.get('draft').value,'newer edit');assert.equal(f.nodes.get('send').disabled,false);
  assert.equal(f.window.SudaChannelControls.binding.join,'new-join');assert.equal(f.sentMutations().length,1,'Command was replayed on recovery');cases++;
 }
 console.log('PASS: '+cases+' channel/DM same-WSS recovery order cases; retired generations, old account revisions, regressed conversation positions, stale sends/privileged commands, allowed recovery, exact cursors and no replay');
})().catch(error=>{console.error(error);process.exitCode=1;});

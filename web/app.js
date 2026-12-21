import {parseOLED, parseParams, parseBank, parsePhrase, parameters, rgba} from './protocol.mjs?v=4';
const $=id=>document.getElementById(id);
const canvas=$('oled'), context=canvas.getContext('2d');
const statusEl=$('status'), logEl=$('log'), voiceModeEl=$('voice-mode'), hardwareModeEl=$('hardware-mode');
const bankLabelEl=$('bank-label'), controlStatusEl=$('control-status'), phraseStatusEl=$('phrase-status');
const frameInfoEl=$('frame-info'), connectionEl=$('connection'), ledEl=$('led'), connectBtn=$('connect'), diagnosticsBtn=$('diagnostics');
const encoder=new TextEncoder(), phraseDecoder=new TextDecoder(), edits=new Map(), drafts=new Set();
const framePixels=new Uint8Array(1024), frameImage=context.createImageData(128,64);
let port, reader, writer, running=false, connecting=false, readTask, pollTask, pending, lastFrame=0, closing, controlState, diagnosticsRequested=false;
let manuallyDisconnected=false;
let lastOledSeq=null, lastOledInverted=null, lastOledOnline=null;
let wakeResolve=null;
const pvsFilter={usbVendorId:0xcafe,usbProductId:0x4003};
const keyLabels=[...'123456789*0#'];
let phraseCache, phraseMetadata, queuedKey=null;
const modes=['VOICE (SPEED/PITCH)','VOICE (MOUTH/THROAT)','SAMPLE','CHROMATIC','BANK','USB EDIT','FIRMWARE UPDATE','DELAY','DELAY FX','TRIM'];
const rejection={hardware:'The physical knob has taken control. Switch hardware mode to edit this parameter here.',locked:'A phrase lock is controlling that parameter during playback.',unavailable:'Voice editing is unavailable during USB editing or a firmware update.',range:'That value is outside the hardware range.',parameter:'The firmware did not recognize this parameter.',syntax:'The firmware could not read this edit.'};
const controlNodes=[], phraseNodes=[];
let lastRenderedControlsKey='';
function wakePoll(){if(wakeResolve){const resolve=wakeResolve;wakeResolve=null;resolve();}}
function sleepPoll(ms){
  return new Promise(resolve=>{
    const timer=setTimeout(()=>{wakeResolve=null;resolve();},ms);
    wakeResolve=()=>{clearTimeout(timer);resolve();};
  });
}
function status(message){if(statusEl.textContent!==message)statusEl.textContent=message;}
function log(line){
  const current=logEl.textContent;
  const next=(current==='No messages yet.'?'':current+'\n')+line;
  logEl.textContent=next.length>12000?next.slice(-12000):next;
  logEl.scrollTop=logEl.scrollHeight;
}
function render(pixels,inverted){const data=rgba(pixels,inverted,frameImage.data);if(data!==frameImage.data)frameImage.data.set(data);context.putImageData(frameImage,0,0);}
function renderControls(state,force=false){
  controlState=state;
  const key=`${running?1:0}|${state?`${state.mode}|${state.busy?1:0}|${state.editable?1:0}|${state.hardware}|${state.locked}|${state.values.join(',')}`:'none'}|${drafts.size}|${edits.size}`;
  if(force||key!==lastRenderedControlsKey){
    lastRenderedControlsKey=key;
    voiceModeEl.textContent=!running?(state?'DISCONNECTED / LAST VALUES':'CONNECT TO READ VALUES'):`${modes[state.mode]}${state.busy?' / PLAYING':''}`;
    hardwareModeEl.textContent=running&&state?modes[state.mode]:'DISCONNECTED';
    parameters.forEach((parameter,index)=>{
      const node=controlNodes[index], bit=1<<index;
      const hardware=Boolean(state?.hardware&bit), locked=Boolean(state?.locked&bit);
      const disabled=!running||!state?.editable||hardware||locked;
      node.card.classList.toggle('hardware',hardware);
      const ownerText=!running||!state?'OFFLINE':locked?'PHRASE LOCK':hardware?'KNOB ACTIVE':!state.editable?'READ ONLY':'WEB EDITABLE';
      if(node.owner.textContent!==ownerText)node.owner.textContent=ownerText;
      const syncValue=state&&!drafts.has(parameter.name)&&!edits.has(parameter.name)?String(state.values[index]):null;
      for(const input of node.inputs){
        input.disabled=disabled;
        if(syncValue!==null&&input.value!==syncValue)input.value=syncValue;
      }
    });
  }
  renderPhraseButtons();
}
function renderPhraseButtons(){
  const ready=phraseCache&&phraseMetadata&&phraseCache.bank===phraseMetadata.bank&&phraseCache.revision===phraseMetadata.revision;
  const bankLabel=phraseMetadata?`BANK ${String(phraseMetadata.bank).padStart(2,'0')}`:'BANK —';
  if(bankLabelEl.textContent!==bankLabel)bankLabelEl.textContent=bankLabel;
  keyLabels.forEach((label,index)=>{
    const node=phraseNodes[index];if(!node)return;
    const {card,kindEl,textEl,locksEl}=node;
    const phrase=phraseCache?.phrases[index];
    card.disabled=!running||!controlState?.editable||!ready||!phrase||phrase.kind==='E';
    card.classList.toggle('playing',Boolean(running&&ready&&phraseMetadata.playing===index));
    card.classList.toggle('empty',phrase?.kind==='E');
    if(card.phraseData===phrase)return;
    card.phraseData=phrase;
    kindEl.textContent=!phrase?'—':phrase.kind==='P'?'PHONETIC':phrase.kind==='S'?'TEXT':'EMPTY';
    textEl.textContent=phrase?.text||(phrase?.kind==='E'?'Unassigned':'Waiting for PVS…');
    locksEl.replaceChildren();
    for(const [bit,name] of [[1,'SPEED / PITCH'],[2,'MOUTH / THROAT'],[4,'RATE / BITS']]){
      if(!(phrase?.locks&bit))continue;
      const badge=document.createElement('span');badge.className='lock-badge';badge.textContent=`LOCK · ${name}`;locksEl.append(badge);
    }
    if(!locksEl.childElementCount){const span=document.createElement('span');span.className='no-locks';span.textContent=phrase?'NO LOCKS':'—';locksEl.append(span);}
    card.title=`Key ${label}${phrase?`: ${phrase.text}`:''}`;
    card.setAttribute('aria-label',`Key ${label}${phrase?`, ${phrase.text||'Unassigned'}`:''}${phrase?.locks?', parameter locks':''}`);
  });
}
keyLabels.forEach((label,index)=>{
  const card=document.createElement('button');card.type='button';card.className='phrase-key';card.id=`phrase-key-${index}`;card.disabled=true;
  card.innerHTML=`<span class="phrase-key-top"><span class="key-number">${label}</span><span class="phrase-kind">—</span></span><span class="phrase-text">Waiting for PVS…</span><span class="phrase-locks"></span>`;
  card.addEventListener('click',()=>{if(running&&!card.disabled){queuedKey=index;phraseStatusEl.textContent=`Starting key ${label}…`;wakePoll();}});
  $('phrase-grid').append(card);
  phraseNodes.push({card,kindEl:card.querySelector('.phrase-kind'),textEl:card.querySelector('.phrase-text'),locksEl:card.querySelector('.phrase-locks')});
});
parameters.forEach(parameter=>{
  const card=document.createElement('div');card.className='parameter';card.id=`control-${parameter.name}`;
  card.innerHTML=`<div class="parameter-top"><label for="${parameter.name}-value">${parameter.label}</label><span class="owner">OFFLINE</span></div><div class="parameter-readout"><input id="${parameter.name}-value" type="number" min="${parameter.min}" max="${parameter.max}" step="1" disabled aria-label="${parameter.label} value"><small>${parameter.unit}</small></div><input id="${parameter.name}-slider" type="range" min="${parameter.min}" max="${parameter.max}" step="1" disabled aria-label="${parameter.label}">`;
  $('controls').append(card);
  const inputs=[...card.querySelectorAll('input')];
  controlNodes.push({card,owner:card.querySelector('.owner'),inputs});
  for(const input of inputs){
    input.addEventListener('input',()=>{
      drafts.add(parameter.name);
      lastRenderedControlsKey='';
      for(const other of inputs)if(other!==input&&input.value!=='')other.value=input.value;
    });
    input.addEventListener('change',()=>{
      drafts.delete(parameter.name);
      const value=Number(input.value);
      if(!input.value||!Number.isInteger(value)||value<parameter.min||value>parameter.max){
        controlStatusEl.textContent=`${parameter.label} must be ${parameter.min}–${parameter.max}.`;renderControls(controlState,true);return;
      }
      if(!running||input.disabled)return;
      edits.set(parameter.name,value);controlStatusEl.textContent=`Sending ${parameter.label.toLowerCase()}…`;wakePoll();
    });
    input.addEventListener('blur',()=>{if(drafts.delete(parameter.name))renderControls(controlState,true);});
  }
});
renderControls(null,true);
async function refreshBank(){
  const bank=await request('bank','bank');phraseMetadata=bank;renderPhraseButtons();
  if(phraseCache?.revision===bank.revision&&phraseCache.bank===bank.bank)return;
  phraseStatusEl.textContent=`Reading bank ${bank.bank}…`;
  const phrases=[];
  for(let key=0;key<12&&running;key++){
    let first,bytes;
    for(let chunk=0;;chunk++){
      let part;
      try{part=await request(`phrase ${key} ${chunk}`,'phrase',chunk,key);}
      catch(error){
        if(!running)throw error;
        // A bank may become shorter between requests. Read its new revision
        // on the next poll instead of disconnecting the instrument.
        phraseStatusEl.textContent='Refreshing the phrase bank…';
        return;
      }
      if(part.revision!==bank.revision||part.bank!==bank.bank)return;
      if(!first){first=part;bytes=new Uint8Array(part.length);}
      if(part.length!==first.length||part.kind!==first.kind||part.locks!==first.locks)return;
      bytes.set(part.bytes,chunk*48);
      if((chunk+1)*48>=first.length)break;
    }
    phrases.push({kind:first.kind,locks:first.locks,text:phraseDecoder.decode(bytes)});
  }
  if(!running)return;
  phraseCache={...bank,phrases};renderPhraseButtons();
  phraseStatusEl.textContent=`Bank ${bank.bank} · ${phrases.filter(phrase=>phrase.kind!=='E').length} loaded phrases`;
}
function rejectPending(message){if(pending){clearTimeout(pending.timer);pending.reject(new Error(message));pending=null;}}
function parseResponseLine(line){
  const pvsIndex=line.indexOf('PVS ');
  if(pvsIndex<0)return null;
  let idx;
  if((idx=line.indexOf('PVS OLED 1 ',pvsIndex))>=0){
    const frame=parseOLED(line.slice(idx));
    if(frame)return {kind:'oled',value:frame};
  }
  if((idx=line.indexOf('PVS PARAMS 1 ',pvsIndex))>=0){
    const params=parseParams(line.slice(idx));
    if(params)return {kind:'params',value:params};
  }
  if((idx=line.indexOf('PVS BANK 1 ',pvsIndex))>=0){
    const bank=parseBank(line.slice(idx));
    if(bank)return {kind:'bank',value:bank};
  }
  if((idx=line.indexOf('PVS PHRASE 1 ',pvsIndex))>=0){
    const phrase=parsePhrase(line.slice(idx));
    if(phrase)return {kind:'phrase',value:phrase};
  }
  return null;
}
async function readLines(){
  const decoder=new TextDecoder();let buffer='';
  try {
    while(running){const {value,done}=await reader.read();if(done)break;buffer+=decoder.decode(value,{stream:true});
      let end;while((end=buffer.indexOf('\n'))>=0){
        const line=buffer.slice(0,end).trim();buffer=buffer.slice(end+1);
        // Nonblocking console diagnostics may end mid-line. A complete
        // protocol packet following them still has its own unique prefix.
        const parsed=parseResponseLine(line);
        if(parsed&&pending&&((parsed.kind==='oled'&&pending.kind==='oled'&&parsed.value.chunk===pending.chunk)||(parsed.kind==='params'&&pending.kind==='params')||(parsed.kind==='bank'&&pending.kind==='bank')||(parsed.kind==='phrase'&&pending.kind==='phrase'&&parsed.value.key===pending.key&&parsed.value.chunk===pending.chunk))){
          const req=pending;pending=null;clearTimeout(req.timer);req.resolve(parsed.value);
        }else if(line&&!parsed)log(line);
      }
      if(buffer.length>16000)buffer='';
    }
  }catch(error){if(running){log(error.message);status(error.message);}}
  finally{if(running)status('USB connection ended. Reconnect PVS to resume.');running=false;rejectPending('USB connection ended.');reader.releaseLock();}
}
async function request(command,kind,chunk,key){
  const response=new Promise((resolve,reject)=>{
    pending={kind,chunk,key,resolve,reject,timer:setTimeout(()=>rejectPending(`No ${kind} response. Update the PVS companion firmware and reconnect.`),1500)};
  });
  try{await writer.write(encoder.encode(command+'\n'));}catch(error){rejectPending(error.message);}
  return response;
}
async function flushPendingActions(){
  if(diagnosticsRequested&&running){
    diagnosticsRequested=false;
    await writer.write(encoder.encode('status\n'));
    // Let the bounded firmware TX queue drain before another response.
    await new Promise(resolve=>setTimeout(resolve,100));
  }
  // One outstanding request at a time; edits cannot interleave OLED chunks.
  if(queuedKey!==null&&running){
    const key=queuedKey;queuedKey=null;
    const state=await request(`key ${key}`,'params');renderControls(state);
    phraseStatusEl.textContent=state.result==='ok'?`Triggered key ${keyLabels[key]}.`:rejection[state.result];
  }
  for(const [name,value] of [...edits]){
    if(!running)break;
    edits.delete(name);
    const state=await request(`set ${name} ${value}`,'params');renderControls(state,true);
    const label=parameters.find(parameter=>parameter.name===name).label;
    controlStatusEl.textContent=state.result==='ok'?`${label} updated on PVS.`:rejection[state.result];
  }
}
async function poll(){
  try{
    while(running){
      await flushPendingActions();
      if(!running)break;
      const first=await request('oled 0','oled',0);
      if(!running)break;
      const unchanged=lastOledSeq!==null&&first.sequence===lastOledSeq&&first.inverted===lastOledInverted&&first.online===lastOledOnline;
      if(!unchanged){
        framePixels.set(first.bytes,0);
        for(let chunk=1;chunk<16&&running;chunk++){
          const part=await request(`oled ${chunk}`,'oled',chunk);
          if(part.sequence!==first.sequence||part.inverted!==first.inverted||part.online!==first.online)throw new Error('Display snapshot interrupted. Reconnect PVS.');
          framePixels.set(part.bytes,chunk*64);
        }
        if(!running)break;
        render(framePixels,first.inverted);
        lastOledSeq=first.sequence;lastOledInverted=first.inverted;lastOledOnline=first.online;
        canvas.setAttribute('aria-label',first.online?'Live PVS OLED display, mirrored from connected hardware.':'Live virtual PVS display for an instrument without an OLED.');
        frameInfoEl.textContent=`LIVE / FRAME ${first.sequence}`;
        connectionEl.textContent=first.online?'LIVE DISPLAY':'VIRTUAL DISPLAY';
        ledEl.classList.add('live');
        status(first.online?'Connected to PVS.':'Connected to PVS. Showing its virtual display; no hardware OLED is connected.');
      }
      lastFrame=Date.now();
      await flushPendingActions();
      if(!running)break;
      const state=await request('params','params');renderControls(state);
      await refreshBank();
      if(controlStatusEl.textContent.startsWith('Connect PVS'))controlStatusEl.textContent='Values follow PVS. Edit any parameter marked WEB EDITABLE.';
      if(running&&!diagnosticsRequested&&queuedKey===null&&!edits.size)await sleepPoll(100);
    }
  }catch(error){if(running){status(error.message);log(error.message);}}
  finally{if(port)await disconnect(false);}
}
function disconnect(manual=true){
  if(manual)manuallyDisconnected=true;
  if(closing)return closing;
  closing=closePort(manual).finally(()=>{closing=null;});return closing;
}
async function closePort(manual){
  running=false;wakePoll();rejectPending('Disconnected.');edits.clear();drafts.clear();diagnosticsRequested=false;queuedKey=null;
  lastOledSeq=lastOledInverted=lastOledOnline=null;
  try{await reader?.cancel();await readTask;}catch{}
  try{writer?.releaseLock();await port?.close();}catch(error){log(error.message);}
  reader=writer=port=null;renderControls(controlState,true);
  connectBtn.textContent='Connect PVS';diagnosticsBtn.disabled=true;ledEl.classList.remove('live');connectionEl.textContent='DISCONNECTED';
  frameInfoEl.textContent=lastFrame?'LAST FRAME / DISCONNECTED':'WAITING FOR HARDWARE';
  controlStatusEl.textContent='Connect PVS to read and edit its six voice parameters.';
  phraseStatusEl.textContent='Disconnected. Reconnect to read the current bank.';
  if(manual)status('Disconnected. Connect PVS to resume the live display.');
}
async function connectPVS(choosePort){
  if(connecting||running)return;
  connecting=true;connectBtn.disabled=true;
  try{
    // Complete the previous connection's cleanup before starting new readers.
    if(closing)await closing;
    if(port)await disconnect(false);
    if(pollTask)await pollTask;
    const selected=await choosePort();
    if(!selected)return;
    await selected.open({baudRate:115200,bufferSize:4096});port=selected;
    await port.setSignals({dataTerminalReady:true});
    reader=port.readable.getReader();writer=port.writable.getWriter();running=true;lastFrame=0;
    lastOledSeq=lastOledInverted=lastOledOnline=null;
    phraseCache=phraseMetadata=null;renderPhraseButtons();
    connectBtn.textContent='Disconnect';diagnosticsBtn.disabled=false;status('Connected. Waiting for the first display snapshot…');
    readTask=readLines();pollTask=poll();
  }catch(error){status(error.name==='NotFoundError'?'No port selected. Connect when you are ready.':error.message);if(port)await disconnect(false);}
  finally{connecting=false;connectBtn.disabled=false;}
}
function autoConnect(){
  if(manuallyDisconnected)return;
  return connectPVS(async()=>{
    const permitted=await navigator.serial.getPorts();
    const candidates=permitted.filter(candidate=>{
      const info=candidate.getInfo();
      return info.usbVendorId===pvsFilter.usbVendorId&&info.usbProductId===pvsFilter.usbProductId;
    });
    if(candidates.length===1)return candidates[0];
    if(candidates.length>1)status('Multiple PVS ports are available. Choose one with Connect PVS.');
    return null;
  });
}
connectBtn.addEventListener('click',async()=>{
  if(connecting)return;
  if(port){connectBtn.disabled=true;await disconnect();await pollTask;connectBtn.disabled=false;return;}
  manuallyDisconnected=false;
  await connectPVS(()=>navigator.serial.requestPort({filters:[pvsFilter]}));
});
diagnosticsBtn.addEventListener('click',()=>{if(running){diagnosticsRequested=true;wakePoll();}});
$('scale').addEventListener('change',()=>{const scale=Number($('scale').value);canvas.style.width=`${128*scale}px`;canvas.style.height=`${64*scale}px`;});
render(new Uint8Array(1024),false);
if(!('serial' in navigator)||!window.isSecureContext){connectBtn.disabled=true;status('Open this page in desktop Chrome or Edge at localhost or over HTTPS to connect to PVS.');}
else{
  navigator.serial.addEventListener('connect',()=>{void autoConnect();});
  navigator.serial.addEventListener('disconnect',event=>{
    if(event.target===port||event.port===port)void disconnect(false);
  });
  void autoConnect();
}

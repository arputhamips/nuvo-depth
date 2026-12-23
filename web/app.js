const THEME_STORAGE_KEY = 'nuvo-console-theme';

function savedTheme() {
  try {
    const value = localStorage.getItem(THEME_STORAGE_KEY);
    return value === 'light' || value === 'dark' ? value : null;
  } catch (_) { return null; }
}

function systemTheme() {
  return window.matchMedia?.('(prefers-color-scheme: light)').matches ? 'light' : 'dark';
}

function applyTheme(theme, persist = false) {
  const selected = theme === 'light' ? 'light' : 'dark';
  document.documentElement.dataset.theme = selected;
  document.documentElement.style.colorScheme = selected;
  document.querySelector('meta[name="theme-color"]')?.setAttribute('content', selected === 'light' ? '#f3f4f5' : '#111316');
  const toggle = document.getElementById('themeToggle');
  if (toggle) {
    const next = selected === 'light' ? 'dark' : 'light';
    toggle.setAttribute('aria-label', `Use ${next} theme`);
    toggle.setAttribute('title', `Use ${next} theme`);
    toggle.setAttribute('aria-pressed', String(selected === 'light'));
  }
  if (persist) {
    try { localStorage.setItem(THEME_STORAGE_KEY, selected); } catch (_) {}
  }
}

applyTheme(savedTheme() || systemTheme());

const $ = id => document.getElementById(id);

let lastHealthRun = '', lastHealthPublished = null, lastHealthAt = 0;
let encoding = null;
let encodedPolling = false, encodedSocket = null, encodedFrameAt = 0;
let decoder = null, decoderCodec = '', encodedLastSequence = 0;
let encodedWaitingForKeyframe = true;
let encodedGeneration = 0, encodedArrival = 0, encodedLastPresented = 0;
let jpegDecodeBusy = false, pendingJpeg = null;
const encodedMetadata = new Map();
let encodedRetryTimer = null;
let encodedRetryDelay = 1000;
let encodedPollToken = 0;
let encodingFormDirty = false, encodingPreviewPending = false;
let stereo = null, algorithmFormDirty = false, activeStereoBackend = '';
let exposure = null, exposureFormDirty = false, exposurePending = null;
let csrf = '';
const configurationRevisions = new Map(), latestConfigurationRevisions = new Map();
let selectedPage = '';
let lastHealth = null, calibrationSession = null, calibrationOriginalSource = null;
let calibrationAutoCapture=false,calibrationCaptureBusy=false;
let calibrationDetectTimer=null,calibrationDetectToken=0,calibrationDetectInFlight=false,calibrationDetectUnsupported=false;
let calibrationDetect=null,calibrationDetectAt=0,calibrationPrevDetect=null;
let calibrationHoldStartMs=null,calibrationHoldFraction=0,calibrationMotionPx=null;
let calibrationCooldownUntil=0,lastCalibrationSource='',calibrationAudioContext=null;
const CALIBRATION_STEADY_MAX_PX=1.8,CALIBRATION_HOLD_MS=400,CALIBRATION_COOLDOWN_MS=750,CALIBRATION_DETECT_INTERVAL_MS=250,CALIBRATION_DETECT_STALE_MS=1800;

let calibrationReadiness = null;
let supportReport = null;
let depthOutputRate = null;
const formControllers = new Map();
const restoredDraftForms = new Set();
const performanceModel = {run:null, published:null, samples:[], latest:null, stale:false};
const signalModel = {run:null, samples:[]};
const SVG_NS='http://www.w3.org/2000/svg';
const STAGE_SHORT={'Rectification':'rect','Stereo preparation':'prep','Stereo match':'match','Disparity filtering':'filter','Depth + overhead':'other'};
let analysisTarget = 10;
const OUTPUT_PRODUCTS = [
  ['left_mono','Left mono · unrectified',1], ['right_mono','Right mono · unrectified',1],
  ['left_rgb','Left RGB · unrectified',3], ['right_rgb','Right RGB · unrectified',3],
  ['left_rectified','Left mono · rectified',1], ['right_rectified','Right mono · rectified',1],
  ['left_rectified_rgb','Left RGB · rectified',3], ['right_rectified_rgb','Right RGB · rectified',3],
  ['rectified_stereo','Stereo side by side · rectified mono',2],
  ['rectified_stereo_rgb','Stereo side by side · rectified RGB',6],
  ['disparity','Disparity · float32 matching-grid pixels',4], ['depth','Depth · float32 metres (optical-axis Z)',4],
  ['confidence','Matcher support · binary 0 / 255',1], ['validity','Depth validity · 1 means valid',1]
];
let capabilities = null;
let outputSettings = window.NuvoDeviceSettings.outputRecipe('depth');
let outputReception = null, viewerPaused = false, calibrationPaused = false, pageActive = true;
let previewCadence = 5;
const previewVisible={viewer:false,calibration:false};
let receivingTimes = [];
let wifiDirty=false, wiredDirty=false, transportState=null, deliveryPolicyBusy=false;
let outputDeliveryPath='', outputDeliveryPathChosen=false, lastRecipeTarget='';
let pictureQualityDirty=false, pictureQualityBusy=false, previewSourceDirty=false, previewSourceBusy=false;
let setupStatus=null, lastHealthOkAt=0, healthReachable=false;
const VIEW_PREFERENCES_KEY='nuvo-console-view';
let viewPreferences={colourMap:'viridis',rowGuides:false};
try{const saved=JSON.parse(localStorage.getItem(VIEW_PREFERENCES_KEY)||'null');if(saved&&['viridis','inferno','grey'].includes(saved.colourMap))viewPreferences={colourMap:saved.colourMap,rowGuides:saved.rowGuides===true};}catch(_){}
let lastPreviewMetadata=null, pendingViewSource=null;
try {
  const saved=JSON.parse(localStorage.getItem('nuvo-application-outputs')||'null');
  if(saved&&Array.isArray(saved.products)&&saved.products.length<=14&&saved.products.every(p=>OUTPUT_PRODUCTS.some(x=>x[0]===p))&&
    saved.cadence_hz>0&&saved.cadence_hz<=60&&saved.preview_cadence_hz>0&&saved.preview_cadence_hz<=60&&
    ['auto','best_effort','exact'].includes(saved.delivery)){
    outputSettings=window.NuvoDeviceSettings.normalizeOutputSelection({...outputSettings,...saved});

  }
} catch (_) {}

function outputBandwidth(products,width,height,cadence,matchingWidth=width,matchingHeight=height) {
  const bytes=window.NuvoDeviceSettings.outputFrameBytes(products,{width,height,matchingWidth,matchingHeight},OUTPUT_PRODUCTS);
  return {frame_bytes:bytes, bytes_per_second:bytes*cadence};
}
function outputDraft(){
  return window.NuvoDeviceSettings.normalizeOutputSelection({enabled:$('outputDataEnabled').checked,
    products:[...document.querySelectorAll('[name="outputProduct"]:checked')].map(x=>x.value),
    cadence_hz:Number($('outputCadence').value),delivery:$('outputDelivery').value,
    preview:$('outputPictureEnabled').checked,preview_cadence_hz:Number($('outputPictureCadence').value)});
}
function fillOutputDraft(value){
  const name=window.NuvoDeviceSettings.outputRecipeName(value),task=name==='depth_reference'?'depth':name==='picture'?'camera':name;
  document.querySelectorAll('[name="outputProduct"]').forEach(input=>input.checked=value.products.includes(input.value));
  document.querySelectorAll('[name="outputTask"]').forEach(input=>input.checked=input.value===task);
  $('outputPreset').value=name==='picture'?'camera':name;
  $('outputCadence').value=value.cadence_hz;$('outputPictureCadence').value=value.enabled&&value.preview?value.cadence_hz:value.preview_cadence_hz;
  $('outputDelivery').value=value.delivery;$('outputDataEnabled').checked=value.enabled;$('outputPictureEnabled').checked=value.preview;
  $('outputCameraReference').checked=name==='depth_reference';$('outputAdvanced').open=name==='custom';
}
function outputApplicationTarget(){
  if(!transportState?.paths)return {origin:location.origin};
  const option=$('outputPathAddress').selectedOptions[0];
  return {origin:location.origin,path:outputDeliveryPath,address:option?.value||'',interface:option?.dataset.interface||''};
}
function updateOutputDelivery(draft){
  const D=window.NuvoDeviceSettings,c=capabilities?.connection||transportState?.connection;
  const labels={...D.DELIVERY_PATHS,usb_host_adapter:'USB network adapter · not USB-C device mode',other:'Other camera-side connection'};
  $('outputConnection').textContent=c?`This browser’s camera connection: ${labels[c.path]||c.kind?.replaceAll('_',' ')||'Unknown path'} · ${c.interface||'interface unknown'}${c.local_address?' · '+c.local_address:''}`:'This browser’s camera connection: connection discovery unavailable';
  $('viewerConnection').textContent=$('outputConnection').textContent;$('calibrationConnection').textContent=$('outputConnection').textContent;
  // Until the user picks a path, follow the first ready one, preferring this
  // browser's own connection, so the page never opens on a dead link.
  if(!outputDeliveryPathChosen){
    const preferred=D.DELIVERY_PATHS[c?.path]?c.path:'';
    const order=[...new Set([preferred,'ethernet','usb_device','wifi'].filter(Boolean))];
    const next=(transportState?.paths&&order.find(path=>D.deliveryPathModel(transportState,path,draft).ready))||outputDeliveryPath||preferred||'ethernet';
    if(next!==outputDeliveryPath){outputDeliveryPath=next;$('outputPathAddress').replaceChildren();delete $('outputPathAddress').dataset.optionsKey;}
  }
  document.querySelectorAll('[name="outputPath"]').forEach(input=>input.checked=input.value===outputDeliveryPath);
  document.querySelectorAll('[data-output-path-state]').forEach(item=>item.textContent=D.deliveryPathModel(transportState,item.dataset.outputPathState,draft).reason);
  const model=D.deliveryPathModel(transportState,outputDeliveryPath,draft),select=$('outputPathAddress');
  const optionsKey=JSON.stringify([outputDeliveryPath,model.addresses]);
  if(select.dataset.optionsKey!==optionsKey){
    const previous=select.value;select.replaceChildren();
    for(const item of model.addresses){const option=document.createElement('option');option.value=item.address;option.dataset.interface=item.interface;option.textContent=`${item.address} · ${item.interface}`;select.append(option);}
    if(previous&&!model.addresses.some(item=>item.address===previous)){const option=document.createElement('option');option.value=previous;option.textContent=previous+' · no longer reported';option.disabled=true;select.append(option);}
    if(previous)select.value=previous;select.dataset.optionsKey=optionsKey;
  }
  $('outputPathAddressLabel').hidden=!model.discovered||!model.addresses.length;select.disabled=!model.ready;
  const target=outputApplicationTarget();
  let error=model.discovered&&!model.ready?model.reason:'';
  if(model.discovered&&model.ready&&!model.addresses.some(item=>item.address===target.address&&item.interface===target.interface))error='Choose a currently reported camera address.';
  const origin=new URL(location.origin),port=Number(origin.port||(origin.protocol==='https:'?443:80));
  if(model.discovered&&transportState.listener?.port&&port!==transportState.listener.port)error='Open the direct device HTTPS console to generate this route. Its gateway port differs from this console address.';
  if(draft.preview&&encoding?.mode==='raw')error='The shared picture encoder is off. Enable it explicitly in System → Preview encoder.';
  if(draft.enabled&&encoding?.mode==='encoded')error='Uncompressed network data is off. Enable it explicitly in System → Preview encoder.';
  if(draft.enabled&&draft.preview&&capabilities?.paired_stream?.supported!==true)error='Paired outputs are unavailable on this device. Choose data or pictures separately, or update the device.';
  if(draft.enabled&&draft.preview&&draft.delivery==='exact')error='Paired outputs use best-effort capture association. Choose Auto or Best effort; Exact is available only for standalone data.';
  if(draft.enabled&&draft.delivery==='exact'&&outputDeliveryPath==='wifi')error='Wi-Fi uses best-effort delivery. Choose Best effort in Advanced products and delivery.';
  $('outputPathStatus').textContent=error||(!model.discovered?model.reason:'Camera connection ready. Choose an address your application can reach.');
  $('outputUsbDetails').hidden=outputDeliveryPath!=='usb_device';
  $('outputPathIdentity').textContent=`${origin.protocol==='https:'?'TLS device identity':'Development console (HTTP)'}: ${location.origin}. The selected IP sets the application TCP destination; client and OS routing still apply. TLS verification and this browser connection stay unchanged.`;
  $('outputWifiAdvice').hidden=outputDeliveryPath!=='wifi';
  $('outputWifiAdvice').textContent=draft.enabled?'Numeric depth stays numeric over Wi-Fi. Requested rate must fit the link; a compressed picture can be chosen separately for viewing.':`Shared ${encoding?.codec?.toUpperCase()||'JPEG / H.264'} picture · ${encoding?.source?.replaceAll('_',' ')||'source not loaded'}. This is a visualization, not numeric depth.`;
  $('outputUsePicture').hidden=outputDeliveryPath!=='wifi'||draft.preview;
  if(!$('outputRecipe').hidden&&(lastRecipeTarget!==JSON.stringify(target)||error))$('outputRecipe').hidden=true;
  $('outputApply').disabled=!!error;
  return {target,error,discovered:model.discovered};
}
function updateOutputBudget() {
  const paired=$('outputDataEnabled').checked&&$('outputPictureEnabled').checked;
  if(paired)$('outputPictureCadence').value=$('outputCadence').value;
  $('outputPictureCadence').readOnly=paired;
  $('outputPictureRateNote').textContent=paired?'Pictures and raw / numeric data use the same requested rate for capture pairing. Start at 1–2 frames/s; pairing still depends on available matching captures. Capture association does not align pixels; read each product’s grid metadata.':'';
  const draft=outputDraft(),products=draft.products,cadence=draft.cadence_hz;
  const width=lastHealth?.image_width||728,height=lastHealth?.image_height||544;
  const estimate=outputBandwidth(draft.enabled?products:[],width,height,cadence,lastHealth?.depth_width||width,lastHealth?.depth_height||height);
  const name=window.NuvoDeviceSettings.outputRecipeName(draft),route=updateOutputDelivery(draft);
  $('outputReferenceLabel').hidden=!['depth','depth_reference'].includes(name)||!draft.enabled;
  $('outputValidityNote').hidden=!draft.enabled||!products.includes('depth');$('outputPictureRateLabel').hidden=!draft.preview;
  $('outputBandwidth').textContent=`Raw / numeric: ${(estimate.bytes_per_second/1048576).toFixed(2)} MiB/s estimate · image grid ${width} × ${height} · depth grid ${lastHealth?.depth_width||width} × ${lastHealth?.depth_height||height}`+(draft.preview?' · compressed picture size varies with the scene.':'');
  const pictureSource=encoding?`${encoding.source.replaceAll('_',' ')} · ${encoding.codec.toUpperCase()}`:'source not loaded';
  const parts=[];if(draft.enabled)parts.push(`${window.NuvoDeviceSettings.outputSelectionLabel(draft)} · ${cadence} frames/s`);
  if(draft.preview)parts.push(`Encoded pictures: ${pictureSource} · up to ${draft.preview_cadence_hz} frames/s`);
  $('outputSelectionSummary').textContent=parts.join(' + ')||'Choose at least one output';
  if(route.discovered)$('outputSelectionSummary').textContent+=` · ${window.NuvoDeviceSettings.DELIVERY_PATHS[route.target.path]}${route.target.address?' · '+route.target.address:''}`;
  $('outputScope').textContent='My application only. Generating code starts no browser stream and changes no shared device settings.';
  const state=window.NuvoDeviceSettings.outputSelectionStatus(outputSettings,draft,null);
  $('outputPending').textContent=state.dirty?'Editing application recipe · not saved yet':'Application recipe ready';$('outputDiscard').disabled=!state.dirty;
  $('outputRequested').textContent='The application starts its own subscriptions when this code runs.';
  $('outputReceiving').textContent='Application reception is not monitored by this browser.';$('outputWarning').textContent=route.error;
  renderOutputSpec(draft,width,height,lastHealth?.depth_width||width,lastHealth?.depth_height||height);
}
const MATCHING_GRID_PRODUCTS=new Set(['disparity','depth','confidence','validity']);
const OUTPUT_TYPES={disparity:'float32 px',depth:'float32 m',confidence:'uint8 0/255',validity:'uint8 0/1'};
function renderOutputSpec(draft,width,height,depthWidth,depthHeight){
  const rows=[];
  if(draft.enabled)for(const name of draft.products){
    const product=OUTPUT_PRODUCTS.find(item=>item[0]===name);if(!product)continue;
    const stereo=name.startsWith('rectified_stereo'),grid=MATCHING_GRID_PRODUCTS.has(name)?`${depthWidth} × ${depthHeight}`:`${stereo?2*width:width} × ${height}`;
    const type=OUTPUT_TYPES[name]||(product[2]%3===0?'uint8 RGB':'uint8 mono');
    rows.push([product[1],grid,type,`${draft.cadence_hz} fps`]);
  }
  if(draft.preview){
    const source=encoding?encoding.source.replaceAll('_',' '):'source not loaded',grid=encoding?.width&&encoding?.height?`${encoding.width} × ${encoding.height}`:'native';
    rows.push([`Encoded picture · ${source}`,grid,encoding?encoding.codec.toUpperCase():'JPEG / H.264',`≤ ${draft.preview_cadence_hz} fps`]);
  }
  const body=$('outputSpecTable');body.replaceChildren();
  if(!rows.length){const row=document.createElement('tr'),cell=document.createElement('td');cell.colSpan=4;cell.textContent='Choose at least one output';row.append(cell);body.append(row);return;}
  for(const values of rows){const row=document.createElement('tr');values.forEach((text,index)=>{const cell=document.createElement(index?'td':'th');if(!index)cell.scope='row';cell.textContent=text;row.append(cell);});body.append(row);}
}
function outputLimits(){return {width:lastHealth?.image_width||728,height:lastHealth?.image_height||544,
  matchingWidth:lastHealth?.depth_width,matchingHeight:lastHealth?.depth_height,
  supportedProducts:capabilities?.products,qualified:true,bytesPerSecond:Number.MAX_SAFE_INTEGER,
  maxFrameBytes:capabilities?.stream_admission?.raw_maximum_wire_bytes,rawEnabled:encoding?.mode!=='encoded'};}
function updatePreviewSourceControls(){
  $('previewSource').disabled=!encoding||previewSourceBusy;
  $('previewSourceApply').disabled=!encoding||previewSourceBusy;
  $('previewSourceReset').disabled=!previewSourceDirty||previewSourceBusy;
  $('previewSourceApply').hidden=!previewSourceDirty&&!previewSourceBusy;$('previewSourceReset').hidden=!previewSourceDirty&&!previewSourceBusy;
  updateViewButtons();
}
function initializeOutputControls() {
  for(const [title,products] of [['Camera images',OUTPUT_PRODUCTS.slice(0,10)],['Measurements and masks',OUTPUT_PRODUCTS.slice(10)]]){
    const group=document.createElement('fieldset'),legend=document.createElement('legend');legend.textContent=title;group.append(legend);
    for(const [name,label] of products){const item=document.createElement('label'),input=document.createElement('input');input.type='checkbox';input.name='outputProduct';input.value=name;item.append(input,document.createTextNode(label));group.append(item);}
    $('outputProductChoices').append(group);
  }
  fillOutputDraft(outputSettings);
  const choose=name=>{const previous=outputDraft(),recipe=window.NuvoDeviceSettings.outputRecipe(name);fillOutputDraft({...recipe,cadence_hz:previous.preview?Math.min(2,recipe.cadence_hz):recipe.cadence_hz,preview:previous.preview,preview_cadence_hz:previous.preview_cadence_hz});$('outputSaveState').textContent='';$('outputRecipe').hidden=true;updateOutputBudget();};
  document.querySelectorAll('[name="outputTask"]').forEach(input=>input.addEventListener('change',()=>choose(input.value)));
  $('outputPreset').addEventListener('change',()=>{if($('outputPreset').value!=='custom')choose($('outputPreset').value);else $('outputAdvanced').open=true;});
  $('outputCameraReference').addEventListener('change',()=>choose($('outputCameraReference').checked?'depth_reference':'depth'));
  $('outputProductChoices').addEventListener('change',()=>{fillOutputDraft(outputDraft());$('outputAdvanced').open=true;updateOutputBudget();});
  $('outputPictureEnabled').addEventListener('change',()=>{if($('outputPictureEnabled').checked&&$('outputDataEnabled').checked)$('outputCadence').value=Math.min(2,Number($('outputCadence').value));});
  $('outputForm').addEventListener('input',()=>{$('outputSaveState').textContent='';$('outputRecipe').hidden=true;updateOutputBudget();});
  $('outputForm').addEventListener('change',()=>{$('outputRecipe').hidden=true;updateOutputBudget();});
  document.querySelectorAll('[name="outputPath"]').forEach(input=>input.addEventListener('change',()=>{outputDeliveryPath=input.value;outputDeliveryPathChosen=true;$('outputPathAddress').replaceChildren();delete $('outputPathAddress').dataset.optionsKey;$('outputRecipe').hidden=true;updateOutputBudget();}));
  $('outputUsePicture').addEventListener('click',()=>{$('outputPictureEnabled').checked=true;if($('outputDataEnabled').checked)$('outputCadence').value=Math.min(2,Number($('outputCadence').value));$('outputRecipe').hidden=true;updateOutputBudget();});
  $('outputDiscard').addEventListener('click',()=>{fillOutputDraft(outputSettings);$('outputRecipe').hidden=true;$('outputSaveState').textContent='Draft discarded';updateOutputBudget();});
  $('outputForm').addEventListener('submit',event=>{
    event.preventDefault();try{
      const candidate=outputDraft();window.NuvoDeviceSettings.validateOutputSelection(candidate,outputLimits(),OUTPUT_PRODUCTS);
      const route=updateOutputDelivery(candidate);if(route.error)throw new Error(route.error);
      $('outputRecipe').textContent=window.NuvoDeviceSettings.outputApplicationRecipe(candidate,route.target);lastRecipeTarget=JSON.stringify(route.target);$('outputRecipe').hidden=false;
      outputSettings=candidate;try{localStorage.setItem('nuvo-application-outputs',JSON.stringify(candidate));}catch(_){}
      $('outputSaveState').textContent='Connection code ready · no browser subscription started';updateOutputBudget();
    }catch(error){$('outputWarning').textContent=error.message;}
  });
  $('liveSelectionForm').addEventListener('submit',event=>{event.preventDefault();const rate=Number($('liveCadence').value);if(!Number.isFinite(rate)||rate<1||rate>60)return;if(rate===previewCadence)return;previewCadence=rate;restartStreams();});
  $('liveCadence').addEventListener('change',()=>$('liveSelectionForm').requestSubmit());
  $('viewerPause').addEventListener('click',()=>{viewerPaused=!viewerPaused;restartStreams();});
  $('calibrationPause').addEventListener('click',()=>{calibrationPaused=!calibrationPaused;restartStreams();});
  $('previewSource').replaceChildren(...[...$('streamSource').children].map(item=>item.cloneNode(true)));
  $('previewSource').addEventListener('change',()=>{previewSourceDirty=true;$('previewSourceState').textContent='Editing shared source · not applied';updatePreviewSourceControls();});
  $('previewSourceReset').addEventListener('click',()=>{previewSourceDirty=false;if(encoding)$('previewSource').value=encoding.source;$('previewSourceState').textContent='Source draft discarded';updatePreviewSourceControls();});
  $('previewSourceForm').addEventListener('submit',event=>{event.preventDefault();applySharedSource($('previewSource').value);});
  document.querySelectorAll('[data-view-source]').forEach(button=>button.addEventListener('click',()=>requestViewSource(button.dataset.viewSource)));
  $('viewSwitchAccept').addEventListener('click',()=>{const source=pendingViewSource;pendingViewSource=null;$('viewSwitchConfirm').hidden=true;if(source)applySharedSource(source);});
  $('viewSwitchCancel').addEventListener('click',()=>{pendingViewSource=null;$('viewSwitchConfirm').hidden=true;});
  $('rowGuides').checked=viewPreferences.rowGuides;$('colourMap').value=viewPreferences.colourMap;
  $('rowGuides').addEventListener('change',()=>{viewPreferences.rowGuides=$('rowGuides').checked;saveViewPreferences();updateViewOverlays();});
  $('colourMap').addEventListener('change',()=>{viewPreferences.colourMap=$('colourMap').value;saveViewPreferences();updateViewOverlays();});
  updateViewOverlays();
  updateOutputBudget();
}
function saveViewPreferences(){try{localStorage.setItem(VIEW_PREFERENCES_KEY,JSON.stringify(viewPreferences));}catch(_){}}
// Another client is watching when aggregate preview demand exceeds this browser's own.
function otherPreviewClients(){
  const aggregate=Number(lastHealth?.preview_demand_cadence_hz);
  if(!Number.isFinite(aggregate)||aggregate<=0)return false;
  return aggregate>(encodedPreviewPage()?previewCadence:0)+0.01;
}
function requestViewSource(source){
  if(!encoding||previewSourceBusy||source===encoding.source)return;
  if(otherPreviewClients()){
    pendingViewSource=source;
    $('viewSwitchMessage').textContent=`Another client is receiving the preview. Switching to ${source.replaceAll('_',' ')} changes its picture too.`;
    $('viewSwitchConfirm').hidden=false;$('viewSwitchAccept').focus();return;
  }
  applySharedSource(source);
}
async function applySharedSource(source){
  if(!encoding||previewSourceBusy)return;
  if(encodingFormDirty){$('previewSourceState').textContent='Apply or discard pending Preview encoder changes in System first.';return;}
  previewSourceBusy=true;updatePreviewSourceControls();
  try{const requested={...encoding,source};encoding=await(await api('/api/v1/encoding',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();previewSourceDirty=false;$('previewSourceReset').disabled=true;showEncodingConfig(encoding);$('previewSourceState').textContent='Shared source saved · affects all encoded clients';restartStreams();}
  catch(error){$('previewSourceState').textContent=error.message;}
  finally{previewSourceBusy=false;updatePreviewSourceControls();}
}
function updateViewButtons(){
  const source=encoding?.source;
  if(encoding&&!previewSourceDirty&&!previewSourceBusy)$('previewSource').value=source;
  document.querySelectorAll('[data-view-source]').forEach(button=>{button.setAttribute('aria-pressed',String(button.dataset.viewSource===source));button.disabled=!encoding||previewSourceBusy;});
}
function updateViewOverlays(){
  const metadata=lastPreviewMetadata,mapping=window.NuvoFrameCodec.previewValueMapping(metadata);
  const guides=$('rowGuideOverlay');guides.hidden=!viewPreferences.rowGuides;
  if(metadata?.height)guides.style.setProperty('--rows',String(metadata.height));
  const bar=$('viewColorbar');bar.hidden=!mapping;
  $('viewCaption').textContent=mapping?'Preview · 8-bit, lossy · not a measurement':'Preview · lossy';
  if(!mapping)return;
  const lut=window.NuvoFrameCodec.colourLut(viewPreferences.colourMap),stops=[];
  for(let step=0;step<=8;step++){const entry=Math.round(255*step/8)*3;stops.push(`rgb(${lut[entry]} ${lut[entry+1]} ${lut[entry+2]}) ${100-step*12.5}%`);}
  $('viewColorbarRamp').style.background=`linear-gradient(to bottom, ${stops.reverse().join(', ')})`;
  $('viewColorbarUnit').textContent=mapping.unit;$('viewColorbarInvalid').hidden=!mapping.declared;
  const ticks=$('viewColorbarTicks');ticks.replaceChildren();
  if(!mapping.declared){for(const [label,fraction] of [['high',1],['low',0]]){const item=document.createElement('li');item.textContent=label;item.style.top=`${100-fraction*100}%`;ticks.append(item);}return;}
  const values=mapping.unit==='m'?[0.5,1,2,4,8,12]:[0,mapping.high/2,mapping.high].map(value=>Math.round(value));
  for(const value of values){
    const fraction=window.NuvoFrameCodec.valueFraction(value,mapping);if(fraction===null||fraction<0||fraction>1)continue;
    const item=document.createElement('li');item.textContent=String(value);item.style.top=`${100-fraction*100}%`;ticks.append(item);
  }
}
async function refreshCapabilities() {
  try {
    const before=capabilities?.connection?.encoded_products_permitted;
    capabilities=await (await api('/api/v1/capabilities')).json();
    const c=capabilities.connection;
    renderDeviceLink();
    $('outputRecommendation').textContent=`${(c.resource_budget_bytes_per_second/1048576).toFixed(1)} MiB/s ${c.budget_is_measured_capacity?'measured capacity':'resource budget'} for this browser connection. Wi-Fi is best effort. Camera-side interface detection does not identify every network segment to this browser.`;
    updateOutputBudget();
    if(typeof before==='boolean'&&before!==c.encoded_products_permitted)restartStreams();
  } catch(error){$('outputConnection').textContent='Connection information unavailable';}
}

$('themeToggle').addEventListener('click', () => {
  applyTheme(document.documentElement.dataset.theme === 'light' ? 'dark' : 'light', true);
});
const themePreference = window.matchMedia?.('(prefers-color-scheme: light)');
themePreference?.addEventListener?.('change', event => {
  if (!savedTheme()) applyTheme(event.matches ? 'light' : 'dark');
});

function setFlowState(id, text, tone = 'waiting') {
  const status = $(id);
  status.textContent = text;
  status.className = `flow-state ${tone}`;
  updateSetupStrip();
}
function updateSetupStrip(){
  const incomplete=['flowConnectionState','flowCaptureState'].some(id=>!$(id).classList.contains('complete'));
  const readiness=calibrationReadiness?.state;
  const setupIssue=!!(setupStatus&&(setupStatus.reboot_required||setupStatus.capture_error||setupStatus.error));
  $('setupStrip').hidden=!(incomplete||setupIssue||readiness==='calibration_needed'||readiness==='unavailable');
}
const LINK_LABELS={ethernet:'ETH',usb_device:'USB',wifi:'WLAN',usb_host_adapter:'USB adapter'};
function renderDeviceLink(){
  const c=capabilities?.connection;
  $('deviceLink').textContent=c?`${LINK_LABELS[c.path]||c.interface||'Link'} ${c.local_address||''}`.trim():'—';
  $('deviceLink').title=c?`${c.interface||'interface unknown'} · ${c.local_address||'address unknown'}`:'';
}
function setConnectionState(text,tone){
  const element=$('connection');element.textContent=text;element.className=`state state-${tone}`;
}
function updateHealthAge(){
  if(!lastHealthOkAt){$('healthAge').textContent='';return;}
  const age=(Date.now()-lastHealthOkAt)/1000;
  $('healthAge').textContent=age<1.5?'':`${age.toFixed(0)} s`;
  if(healthReachable&&age>6)setConnectionState('Stale','warn');
}

function setMeasurement(id, value, unit) {
  const element = $(id);
  element.textContent = value == null || !Number.isFinite(Number(value)) ? '—' : String(value);
  if (element.textContent === '—') return;
  const suffix = document.createElement('span');
  suffix.className = 'metric-unit';
  suffix.textContent = ` ${unit}`;
  element.append(suffix);
}

const LEGACY_PAGES={overview:'monitor',viewer:'monitor',exposure:'monitor',presets:'monitor',algorithm:'monitor',network:'outputs',device:'system',streaming:'system',diagnostics:'system',recovery:'system',calibration:'calibrate'};
const CONSOLE_PAGES=['monitor','calibrate','outputs','system'];
function openPage(id) {
  const page=CONSOLE_PAGES.includes(id)?id:LEGACY_PAGES[id]||'monitor';
  // Legacy hashes that name a section on the destination page scroll to it.
  const anchored=LEGACY_PAGES[id]?$(id):null;
  if(anchored?.tagName==='DETAILS')anchored.open=true;
  const changed=page!==selectedPage;selectedPage=page;
  document.querySelectorAll('.page').forEach(x=>x.classList.toggle('active',x.id===page));
  document.querySelectorAll('nav [data-page]').forEach(x=>{
    const active=x.dataset.page===page;x.classList.toggle('active',active);
    if(active)x.setAttribute('aria-current','page');else x.removeAttribute('aria-current');
  });
  placePerformanceMonitor(page);
  if(changed)restartStreams();
  if(anchored)requestAnimationFrame(()=>anchored.scrollIntoView({block:'start'}));
  else {window.scrollTo(0,0);requestAnimationFrame(()=>window.scrollTo(0,0));}
  if(page==='system')queueMicrotask(refreshDiagnostics);
}
function navigateToPage(id){
  if(location.hash!==`#${id}`)history.pushState(null,'',`#${id}`);
  openPage(id);
}
document.querySelectorAll('[data-page]').forEach(x => x.onclick = () => navigateToPage(x.dataset.page));
document.querySelectorAll('[data-open]').forEach(x => x.onclick = () => navigateToPage(x.dataset.open));
document.querySelector('.skip-link').addEventListener('click', event => {
  event.preventDefault();
  $('consoleMain').focus();
});
window.addEventListener('hashchange', () => openPage(location.hash.slice(1)));
window.addEventListener('popstate', () => openPage(location.hash.slice(1)));
openPage(location.hash.slice(1));
$('originLabel').textContent = location.origin;
$('encodedEndpoint').textContent = `${location.origin}/api/v1/encoded/latest · WebSocket /api/v1/encoded/stream`;

let sessionBootstrap = null;
async function connectSession() {
  if(!sessionBootstrap)sessionBootstrap=(async()=>{
    const response=await fetch('/api/v1/session',{credentials:'same-origin',cache:'no-store'});
    if(!response.ok)throw new Error('Device connection unavailable');
    const session=await response.json();
    if(!/^[a-f0-9]{64}$/.test(session.csrf||''))throw new Error('Device session is invalid');
    csrf=session.csrf;
  })().finally(()=>{sessionBootstrap=null;});
  return sessionBootstrap;
}
async function api(path,options={}) {
  if(!csrf)await connectSession();
  const previous=csrf;
  const request=()=>window.NuvoDeviceSettings.request(path,options,{csrf,configurationRevisions,latestConfigurationRevisions,
    encodingFormDirty,algorithmFormDirty,exposureFormDirty,safeExposureUs:Number(lastHealth?.exposure_safe_max_us)||8000});
  try{return await request();}
  catch(error){
    if(error.status!==401)throw error;
    // A rejected request has not run. Refresh once, sharing concurrent recovery
    // and preserving the form's original configuration revision on a retry.
    if(csrf===previous)await connectSession();
    return request();
  }
}

async function refreshSetupStatus(){
  try {
    const payload=await(await api('/api/v1/setup/status')).json(),state=payload.result;
    if(!state?.schema_version)return;
    calibrationReadiness=state.calibration_readiness||{state:'unavailable',label:'Status unavailable/error',message:'This device does not expose shared calibration readiness.',next_action:'Inspect device status and the installed software version.'};
    setupStatus=state;
    $('deviceName').textContent=state.display_name||'Nuvo';$('deviceName').title=state.phase||'';
    renderCalibrationReadiness();
    const note=$('setupState');note.hidden=false;
    note.textContent=`${state.display_name||'Nuvo'} · ${state.phase||'Setup pending'}`+
      (state.reboot_required?' · Camera changes require a reboot':'')+
      ` · ${calibrationReadiness.label}`+
      (state.capture_error?` · ${state.capture_error}`:'')+
      (state.error?` · ${state.error}`:'');
    updateSetupStrip();
    return true;
  }catch(_){
    calibrationReadiness={state:'unavailable',label:'Status unavailable/error',message:'Cannot read calibration readiness from the device.',next_action:'Reconnect and inspect setup and capture services.'};
    renderCalibrationReadiness();updateSetupStrip();return false;
  }
}

function renderCalibrationReadiness(){
  const ready=calibrationReadiness||{state:'unavailable',label:'Status unavailable/error',message:'Waiting for shared calibration status.',next_action:'Wait for the device status response.'};
  const tone=ready.state==='calibration_accepted'?'ok':ready.state==='unavailable'?'bad':'warn';
  $('calibrationState').textContent=ready.label;$('calibrationState').className=`state state-${tone}`;
  $('calibrationState').title=`${ready.message} Next: ${ready.next_action}`;
  $('calibrationReadinessTitle').textContent=ready.label;
  $('calibrationReadinessMessage').textContent=ready.message;
  $('calibrationReadinessAction').textContent=ready.next_action;
  $('calibrationActiveNow').textContent=`${lastHealth?.calibration_sha256?lastHealth.calibration_sha256.slice(0,16)+'…':'Not loaded'} · ${ready.label}`;
}

async function refreshTransport() {
  try {
    transportState=await(await api('/api/v1/transport')).json();
    renderDeliveryPermissions();updateOutputBudget();
  } catch(error){$('transportState').textContent='Delivery permission status unavailable';$('transportError').textContent=error.message;}
}
function renderDeliveryPermissions(){
  const state=transportState,supported=typeof state?.wifi_enabled==='boolean';
  const pending=state?.transaction?.status==='pending',expired=state?.transaction?.status==='expired';
  if(!wifiDirty)$('wifiEnabled').checked=state?.wifi_enabled===true;
  if(!wiredDirty)$('wiredPreference').value=state?.preference||'auto';
  $('wifiEnabled').disabled=!supported||deliveryPolicyBusy;$('wiredPreference').disabled=!supported||deliveryPolicyBusy;
  $('wifiApply').disabled=!supported||!wifiDirty||pending||deliveryPolicyBusy;
  $('wiredApply').disabled=!supported||!wiredDirty||pending||deliveryPolicyBusy||$('wiredPreference').value==='off';
  $('wifiConfirm').hidden=!pending;$('wifiRollback').hidden=!(pending||expired);
  $('wifiConfirm').disabled=deliveryPolicyBusy;$('wifiRollback').disabled=deliveryPolicyBusy;
  $('transportState').textContent=`Configured preference: ${state?.preference||'unknown'}. Preferences do not select the application's address.`;
  $('wifiState').textContent=wifiDirty?'Editing WLAN raw / numeric permission · not applied':!supported?'Separate WLAN raw / numeric permission requires an updated gateway.':`WLAN raw / numeric outputs: ${state.wifi_enabled?'allowed':'blocked'}${state.preference==='off'?' · master Off still blocks all product delivery':''}.`;
  $('wiredState').textContent=wiredDirty?'Editing wired preference · not applied':'Wired preference unchanged';
  const transaction=state?.transaction?.status;
  $('deliveryTransactionState').textContent=pending?'Device-wide change is provisional. Confirm it or undo; it rolls back after 60 seconds.':expired?'The change expired. Undo it or refresh the restored device policy.':transaction==='confirmed'?'Delivery permissions confirmed device-wide.':transaction==='rolled_back'?'Previous delivery permissions restored.':state?.transaction===null?'Pending-change status unavailable.':'No provisional delivery change.';
}
$('wifiEnabled').addEventListener('change',()=>{wifiDirty=$('wifiEnabled').checked!==transportState?.wifi_enabled;renderDeliveryPermissions();});
$('wiredPreference').addEventListener('change',()=>{wiredDirty=$('wiredPreference').value!==transportState?.preference;renderDeliveryPermissions();});
async function deliveryPolicyAction(operation,scope){
  if(deliveryPolicyBusy)return;
  const errorId=scope==='wired'?'transportError':'wifiError';$(errorId).textContent='';
  try{
    const patch=operation!=='stage'?null:scope==='wired'?window.NuvoDeviceSettings.wiredTransportPatch($('wiredPreference').value,transportState):{wifi_enabled:$('wifiEnabled').checked};
    deliveryPolicyBusy=true;renderDeliveryPermissions();
    await api('/api/v1/transport/'+operation,{method:'POST',headers:{'Content-Type':'application/json'},body:patch?JSON.stringify(patch):''});
    if(operation==='stage'){if(scope==='wired')wiredDirty=false;else wifiDirty=false;}
    await refreshTransport();await refreshCapabilities();
  }catch(error){$(errorId).textContent=error.message;}
  finally{deliveryPolicyBusy=false;renderDeliveryPermissions();}
}
$('wifiApply').addEventListener('click',()=>deliveryPolicyAction('stage','wifi'));
$('wiredApply').addEventListener('click',()=>deliveryPolicyAction('stage','wired'));
$('wifiConfirm').addEventListener('click',()=>deliveryPolicyAction('confirm'));
$('wifiRollback').addEventListener('click',()=>deliveryPolicyAction('rollback'));

function showEncodingConfig(value) {
  $('streamMode').value=value.mode; $('streamCodec').value=value.codec;
  $('streamEncoderEnabled').checked=value.mode!=='raw';
  $('streamRawEnabled').checked=value.mode!=='encoded';
  $('streamSource').value=value.source; $('streamWidth').value=value.width;
  $('streamHeight').value=value.height; $('streamFps').value=value.cadence_hz;
  $('streamBitrate').value=value.bitrate_bps; $('streamQuality').value=value.jpeg_quality;
  $('streamKeyframes').value=1; $('streamThreads').value=value.threads;
  $('streamLowLatency').checked=value.low_latency; $('streamPreset').value=value.preset;
  if(!encodedFrameAt)$('encodedFormat').textContent=value.mode==='raw'?'Picture encoder off':'Waiting for a decoded picture';
  updateEncodingFields();
  setFormBaseline('encodingForm');
  updatePictureQuality();
  updateViewButtons();
  if(typeof updateCalibrationSourceHint==='function')updateCalibrationSourceHint();
}

function updatePictureQuality(){
  if(!encoding)return;
  const choices=['compact','balanced','detail'],field=encoding.codec==='jpeg'?'jpeg_quality':'bitrate_bps';
  if(!pictureQualityDirty)$('pictureQuality').value=choices.find(choice=>window.NuvoDeviceSettings.pictureQualityConfiguration(encoding,choice)[field]===encoding[field])||'custom';
  $('pictureQuality').disabled=pictureQualityBusy;
  const choice=$('pictureQuality').value;
  const selected=choice==='custom'?encoding:window.NuvoDeviceSettings.pictureQualityConfiguration(encoding,choice);
  $('pictureQualityDetail').textContent=`${encoding.codec.toUpperCase()} · ${encoding.source.replaceAll('_',' ')} · rate ceiling ${encoding.cadence_hz} frames/s. ${encoding.codec==='jpeg'?'JPEG quality '+selected.jpeg_quality+' / 100':'H.264 target bitrate '+(selected.bitrate_bps/1000000).toFixed(1)+' Mbit/s (not a link-speed guarantee)'}.${encoding.mode==='raw'?' Encoder is currently off; applying quality will not enable it.':''}`;
  $('pictureQualityApply').disabled=pictureQualityBusy||choice==='custom'||selected[field]===encoding[field];
}
$('pictureQuality').addEventListener('change',()=>{pictureQualityDirty=true;$('pictureQualityState').textContent='Editing shared quality · not applied';updatePictureQuality();});
$('pictureQualityApply').addEventListener('click',async()=>{
  if(!encoding||pictureQualityBusy)return;
  $('pictureQualityState').textContent='Applying shared picture quality…';pictureQualityBusy=true;updatePictureQuality();
  try{
    if(encodingFormDirty)throw new Error('Apply or discard pending Preview encoder changes in System first.');
    const requested=window.NuvoDeviceSettings.pictureQualityConfiguration(encoding,$('pictureQuality').value);
    encoding=await (await api('/api/v1/encoding',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();
    pictureQualityDirty=false;encodingPreviewPending=encoding.mode!=='raw';showEncodingConfig(encoding);restartStreams();
    $('pictureQualityState').textContent=encoding.mode==='raw'?'Saved device-wide · picture encoder remains off':'Saved device-wide · waiting for a picture with the requested settings';
  }catch(error){$('pictureQualityState').textContent=error.message;}
  finally{pictureQualityBusy=false;updatePictureQuality();}
});

function updateEncodingFields(){
  const enabled=$('streamEncoderEnabled').checked;
  const h264=$('streamCodec').value==='h264';
  for(const id of ['streamCodec','streamSource','streamWidth','streamHeight','streamFps']){
    $(id).disabled=!enabled;$(id).closest('label').classList.toggle('inactive',!enabled);
  }
  for(const id of ['streamBitrate','streamKeyframes','streamThreads','streamPreset','streamLowLatency']){
    $(id).disabled=!enabled||!h264;$(id).closest('label').classList.toggle('inactive',!enabled||!h264);
  }
  $('streamQuality').disabled=!enabled||h264;$('streamQuality').closest('label').classList.toggle('inactive',!enabled||h264);
  $('encoderSettings').classList.toggle('inactive',!enabled);
}
$('streamCodec').addEventListener('change',updateEncodingFields);
$('streamEncoderEnabled').addEventListener('change',()=>{$('streamRawEnabled').checked=true;updateEncodingFields();});

function encodedFrameMatchesConfiguration(metadata) {
  const revision=(latestConfigurationRevisions.get('/api/v1/encoding')||configurationRevisions.get('/api/v1/encoding'))?.replaceAll('"','');
  if(metadata.encoding_applied_revision&&revision&&metadata.encoding_applied_revision!==revision)return false;
  return encoding && encoding.mode !== 'raw' && metadata.codec === encoding.codec &&
    metadata.source === encoding.source &&
    (!encoding.width || metadata.width === encoding.width) &&
    (!encoding.height || metadata.height === encoding.height);
}

$('encodingForm').addEventListener('input', () => {
  encodingFormDirty=true;
  $('encodingSaveState').textContent='Unsaved changes';
});

$('encodingReset').addEventListener('click', () => {
  if (!encoding) return;
  encodingFormDirty=false;
  showEncodingConfig(encoding);
  configurationRevisions.set('/api/v1/encoding',latestConfigurationRevisions.get('/api/v1/encoding'));
  $('encodingError').textContent='';
  $('encodingSaveState').textContent='Reset to saved device settings';
});

async function refreshEncoding() {
  try {
    const updated=await (await api('/api/v1/encoding')).json();
    const changed=!encoding||JSON.stringify(updated)!==JSON.stringify(encoding);
    encoding=updated;
    if(!previewSourceDirty&&!previewSourceBusy)$('previewSource').value=encoding.source;updatePreviewSourceControls();
    if(!encodingFormDirty)showEncodingConfig(encoding);
    else if(changed)$('encodingSaveState').textContent='Device changed · review and apply';
    if(changed){encodingPreviewPending=encoding.mode!=='raw';restartStreams();updateOutputBudget();}
    $('encodingError').textContent='';
    const delivery = encoding.mode === 'both' ? 'Network data + preview' : encoding.mode === 'raw' ? 'Network data' : 'Network preview only';
    setFlowState('flowDeliveryState', delivery, encoding.mode === 'encoded' ? 'attention' : 'complete');
  } catch (error) { $('encodingError').textContent=error.message; setFlowState('flowDeliveryState','Waiting'); }
}

function requestedEncoding() {
  const monitor=$('streamEncoderEnabled').checked, raw=$('streamRawEnabled').checked;
  const mode=monitor&&raw?'both':monitor?'encoded':raw?'raw':'';
  return {schema_version:1,mode,codec:$('streamCodec').value,
    source:$('streamSource').value,width:Number($('streamWidth').value),height:Number($('streamHeight').value),
    cadence_hz:Number($('streamFps').value),bitrate_bps:Number($('streamBitrate').value),
    jpeg_quality:Number($('streamQuality').value),keyframe_interval:1,
    threads:Number($('streamThreads').value),low_latency:$('streamLowLatency').checked,preset:$('streamPreset').value};
}

$('encodingForm').addEventListener('submit', async event => {
  event.preventDefault(); $('encodingSaveState').textContent='Applying…'; $('encodingError').textContent='';
  setFormBusy('encodingForm',true);
  try {
    const requested=requestedEncoding();
    if(!requested.mode)throw new Error('Keep uncompressed network data or the compressed preview encoder enabled');
    if ((requested.width===0)!==(requested.height===0)) throw new Error('Set both width and height, or leave both at 0 for native resolution');
    encoding=await (await api('/api/v1/encoding',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();
    encodingFormDirty=false; encodingPreviewPending=encoding.mode!=='raw';
    showEncodingConfig(encoding); restartStreams();
    $('encodingSaveState').textContent=encodingPreviewPending?'Saved · preview syncing…':'Saved · pending encoder confirmation';
  } catch (error) { $('encodingSaveState').textContent=''; $('encodingError').textContent=error.message; }
  finally { setFormBusy('encodingForm',false); }
});

function showStereoConfig(value) {
  const compatible={sgbm_mode:'3way',median_filter_size:0,...value};
  const fields={algorithm:'algorithmType',sgbm_mode:'sgbmMode',min_disparity:'minDisparity',
    search_range:'searchRange',max_disparity:'maxDisparity',block_size:'blockSize',
    uniqueness_ratio:'uniquenessRatio',speckle_window_size:'speckleWindow',
    speckle_range:'speckleRange',disparity_12_max_diff:'disparity12Diff',
    pre_filter_cap:'preFilterCap',bm_pre_filter_size:'bmPreFilterSize',
    bm_texture_threshold:'bmTextureThreshold',specular_threshold:'specularThreshold',
    median_filter_size:'medianFilterSize',
    opencv_threads:'algorithmThreads'};
  for(const [key,id] of Object.entries(fields))$(id).value=compatible[key];
  updateAlgorithmFields();
  updateActiveStereoLabel();
  setFormBaseline('algorithmForm');
  updateAppliedSummaries();
  updateDepthProfileLabel();
}
const STEREO_BACKEND_LABELS={opencv_sgbm_cpu:'Running · OpenCV SGBM on CPU',opencv_bm_cpu:'Running · OpenCV StereoBM on CPU',
  census_sgm_cpu:'Running · 8-bit CS-Census SGM on CPU',
  not_requested:'Idle · no client is requesting depth or disparity',disabled:'Off · matching disabled in this capture mode'};
function stereoBackendLabel(value){return STEREO_BACKEND_LABELS[value]||(value?`Running · ${value.replaceAll('_',' ')}`:'Waiting for the first depth frame');}
const SGBM_MODE_LABELS={'3way':'3-way','standard':'standard 5-path','hh4':'HH4','hh':'HH 8-direction'};
function updateActiveStereoLabel(){
  const state=stereoBackendLabel(activeStereoBackend);
  if(!stereo){$('algorithmActive').textContent=state;return;}
  const mode=stereo.sgbm_mode||'3way',median=Number(stereo.median_filter_size)||0;
  const medianText=median?`${median} × ${median} median`:'no extra median';
  const detail=stereo.algorithm==='sgbm'?`SGBM ${SGBM_MODE_LABELS[mode]||mode} · ${medianText}`:stereo.algorithm==='census_sgm'?`CS-Census SGM ${SGBM_MODE_LABELS[mode]||mode} · ${medianText}`:'StereoBM';
  $('algorithmActive').textContent=`${state} · configured ${detail}`;
}
function restoreDormantStereoInput(id,fallback){
  const input=$(id);if(!input)return;
  const wasDisabled=input.disabled;input.disabled=false;
  let isValid=input.validity.valid;
  if(!isValid){
    const baseline=formControllers.get('algorithmForm')?.baseline.get(id);
    if(baseline!==undefined){
      input.value=baseline;
      isValid=input.validity.valid;
    }
    if(!isValid)input.value=String(fallback);
  }
  input.disabled=wasDisabled;
}
function updateAlgorithmFields(){
  const algo=$('algorithmType').value,bm=algo==='bm',census=algo==='census_sgm';
  document.querySelectorAll('.bm-only').forEach(label=>{
    label.classList.toggle('inactive',!bm);
    label.hidden=!bm;
    label.querySelector('input').disabled=!bm;
  });
  if(!bm){restoreDormantStereoInput('bmPreFilterSize',9);restoreDormantStereoInput('bmTextureThreshold',10);}
  [['blockSize',9],['preFilterCap',31]].forEach(([id,fallback])=>{
    const input=$(id),label=input?.closest('label');if(!input||!label)return;
    label.classList.toggle('inactive',census);
    label.hidden=census;
    input.disabled=census;
    if(census)restoreDormantStereoInput(id,fallback);
  });
  const modeSelect=$('sgbmMode');
  if(modeSelect){
    for(const opt of modeSelect.options){
      if(opt.value!=='3way'){opt.hidden=census;opt.disabled=census;}
    }
    if(census&&modeSelect.value!=='3way')modeSelect.value='3way';
  }
  document.querySelectorAll('.sgbm-only').forEach(label=>{
    label.classList.toggle('inactive',bm);
    label.hidden=bm;
    label.querySelector('select').disabled=bm;
  });
}
function requestedStereo(){
  return {schema_version:1,algorithm:$('algorithmType').value,sgbm_mode:$('sgbmMode').value,
    min_disparity:Number($('minDisparity').value),search_range:Number($('searchRange').value),
    max_disparity:Number($('maxDisparity').value),block_size:Number($('blockSize').value),
    uniqueness_ratio:Number($('uniquenessRatio').value),
    speckle_window_size:Number($('speckleWindow').value),speckle_range:Number($('speckleRange').value),
    disparity_12_max_diff:Number($('disparity12Diff').value),pre_filter_cap:Number($('preFilterCap').value),
    bm_pre_filter_size:Number($('bmPreFilterSize').value),
    bm_texture_threshold:Number($('bmTextureThreshold').value),
    specular_threshold:Number($('specularThreshold').value),
    median_filter_size:Number($('medianFilterSize').value),
    opencv_threads:Number($('algorithmThreads').value)};
}
async function refreshStereo(){
  try{
    const updated=await (await api('/api/v1/stereo')).json();
    const changed=stereo&&JSON.stringify(updated)!==JSON.stringify(stereo);
    stereo=updated;
    if(!algorithmFormDirty)showStereoConfig(stereo);
    else if(changed)$('algorithmSaveState').textContent='Device changed · review and apply';
    $('algorithmError').textContent='';
    const mode=stereo.sgbm_mode||'3way';
    const profile = stereo.algorithm === 'bm' ? 'StereoBM' : stereo.algorithm === 'census_sgm' ? `CS-Census · ${mode.toUpperCase()}` : mode === 'hh' ? 'Quality · HH' : `SGBM · ${mode.toUpperCase()}`;
    setFlowState('flowQualityState', profile, 'complete');
  }catch(error){$('algorithmError').textContent=error.message;setFlowState('flowQualityState','Waiting');}
}
$('algorithmType').addEventListener('change',updateAlgorithmFields);
$('algorithmForm').addEventListener('input',()=>{
  algorithmFormDirty=true;$('algorithmSaveState').textContent='Unsaved changes';
});
$('algorithmReset').addEventListener('click', () => {
  if (!stereo) return;
  algorithmFormDirty=false;
  showStereoConfig(stereo);
  configurationRevisions.set('/api/v1/stereo',latestConfigurationRevisions.get('/api/v1/stereo'));
  $('algorithmError').textContent='';
  $('algorithmSaveState').textContent='Reset to saved device settings';
});
$('algorithmForm').addEventListener('submit',async event=>{
  event.preventDefault();$('algorithmSaveState').textContent='Applying…';$('algorithmError').textContent='';
  setFormBusy('algorithmForm',true);
  try{
    const requested=requestedStereo();
    if(requested.search_range%16!==0||
       requested.min_disparity>=requested.max_disparity||
       requested.max_disparity>requested.min_disparity+requested.search_range){
      throw new Error('Maximum disparity must lie inside the 16-pixel-step search range');
    }
    stereo=await (await api('/api/v1/stereo',{method:'POST',
      headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();
    algorithmFormDirty=false;showStereoConfig(stereo);
    $('algorithmSaveState').textContent='Saved · applies on next depth frame';
  }catch(error){$('algorithmSaveState').textContent='';$('algorithmError').textContent=error.message;}
  finally { setFormBusy('algorithmForm',false); }
});

let depthProfiles=null;
async function loadDepthProfiles(){
  const names=[...$('depthProfileChoice').options].map(option=>option.value).filter(name=>name!=='custom');
  try{
    const response=await fetch('/depth-profiles.json',{cache:'no-store'});
    if(!response.ok)throw new Error('Depth profile catalog unavailable');
    const catalog=await response.json();
    if(catalog.schema_version!==1||catalog.capture?.width!==728||catalog.capture?.height!==544||
       catalog.base_controls?.schema_version!==1||!catalog.profiles)throw new Error('Unsupported depth profile catalog');
    for(const name of names){
      const profile=catalog.profiles[name];
      if(!profile||profile.qualification!=='unqualified_candidate'||profile.depth_rate_guarantee_hz!==null||
         profile.matching?.width!==catalog.capture.width||profile.matching?.height!==catalog.capture.height||
         !profile.controls||typeof profile.label!=='string'||typeof profile.description!=='string'){
        throw new Error('Invalid depth profile catalog');
      }
    }
    depthProfiles=catalog;
    for(const option of $('depthProfileChoice').options)if(catalog.profiles[option.value])option.textContent=catalog.profiles[option.value].label;
    updateDepthProfileLabel();
  }catch(error){depthProfiles=null;$('presetError').textContent=error.message;}
}
loadDepthProfiles();

function updateDepthProfileLabel(){
  if(!depthProfiles||!stereo)return;
  const candidate=algorithmFormDirty?requestedStereo():stereo;
  const name=Object.keys(depthProfiles.profiles).find(key=>{
    const controls={...depthProfiles.base_controls,...depthProfiles.profiles[key].controls};
    return Object.keys(controls).every(field=>controls[field]===candidate[field]);
  })||'custom';
  $('depthProfileChoice').disabled=false;$('depthProfileChoice').value=name;
  $('depthProfileDescription').textContent=name==='custom'?'Custom matcher values. Every control is in Matcher below.':depthProfiles.profiles[name].description;
  $('depthProfileState').textContent=algorithmFormDirty?`Pending · ${name==='custom'?'Custom':depthProfiles.profiles[name].label} · apply below`:'';
}
$('depthProfileChoice').addEventListener('change',()=>{
  const name=$('depthProfileChoice').value;
  if(name==='custom'){openPage('algorithm');return;}
  if(!depthProfiles)return;
  const profile=depthProfiles.profiles[name],config={...depthProfiles.base_controls,...profile.controls};
  for(const [id,value] of Object.entries(window.NuvoDeviceSettings.values('algorithm',config)))$(id).value=value;
  updateAlgorithmFields();
  $('algorithmForm').dispatchEvent(new Event('input',{bubbles:true}));updateDepthProfileLabel();
});

function showExposureConfig(value){
  const fields={mode:'exposureMode',manual_exposure_us:'manualExposure',
    manual_analogue_gain:'manualGain',red_gain:'redGain',blue_gain:'blueGain',
    auto_target_median:'autoTargetMedian',auto_min_median:'autoMinMedian',
    auto_max_median:'autoMaxMedian',auto_min_exposure_us:'autoMinExposure',
    auto_max_exposure_us:'autoMaxExposure',auto_min_analogue_gain:'autoMinGain',
    auto_max_analogue_gain:'autoMaxGain',auto_update_interval_frames:'autoUpdateInterval',
    auto_settle_frames_after_update:'autoSettleFrames'};
  for(const [key,id] of Object.entries(fields))$(id).value=value[key];
  updateExposureFields();
  updateExposureMilliseconds();
  setFormBaseline('exposureForm');
  updateAppliedSummaries();
}
function updateExposureMilliseconds(){
  for(const [input,output] of [['manualExposure','manualExposureMs'],['autoMinExposure','autoMinExposureMs'],['autoMaxExposure','autoMaxExposureMs']]){
    const value=Number($(input).value);
    $(output).textContent=Number.isFinite(value)?(value/1000).toFixed(value%1000===0?0:2):'—';
  }
}
function updateExposureFields(){
  const automatic=$('exposureMode').value==='auto';
  document.querySelectorAll('.manual-exposure').forEach(label=>{
    label.classList.toggle('inactive',automatic);
    label.querySelector('input').disabled=automatic;
  });
  document.querySelectorAll('.auto-exposure').forEach(label=>{
    label.classList.toggle('inactive',!automatic);
    label.querySelector('input').disabled=!automatic;
  });
  document.querySelectorAll('.auto-advanced').forEach(section=>section.classList.toggle('inactive',!automatic));
}
function requestedExposure(){
  return {schema_version:1,mode:$('exposureMode').value,
    manual_exposure_us:Number($('manualExposure').value),
    manual_analogue_gain:Number($('manualGain').value),
    red_gain:Number($('redGain').value),blue_gain:Number($('blueGain').value),
    auto_target_median:Number($('autoTargetMedian').value),
    auto_min_median:Number($('autoMinMedian').value),
    auto_max_median:Number($('autoMaxMedian').value),
    auto_min_exposure_us:Number($('autoMinExposure').value),
    auto_max_exposure_us:Number($('autoMaxExposure').value),
    auto_min_analogue_gain:Number($('autoMinGain').value),
    auto_max_analogue_gain:Number($('autoMaxGain').value),
    auto_update_interval_frames:Number($('autoUpdateInterval').value),
    auto_settle_frames_after_update:Number($('autoSettleFrames').value)};
}
async function refreshExposure(){
  try{
    const updated=await (await api('/api/v1/exposure')).json();
    const changed=exposure&&JSON.stringify(updated)!==JSON.stringify(exposure);
    exposure=updated;
    if(!exposureFormDirty)showExposureConfig(exposure);
    else if(changed)$('exposureSaveState').textContent='Device changed · review and apply';
    $('exposureError').textContent='';
  }catch(error){$('exposureError').textContent=error.message;}
}
$('exposureMode').addEventListener('change',updateExposureFields);
$('exposureForm').addEventListener('input',()=>{
  exposureFormDirty=true;exposurePending=null;updateExposureMilliseconds();
  $('exposureSaveState').textContent='Unsaved changes';
});
$('exposureReset').addEventListener('click',()=>{
  if(exposure)showExposureConfig(exposure);
  exposureFormDirty=false;exposurePending=null;
  configurationRevisions.set('/api/v1/exposure',latestConfigurationRevisions.get('/api/v1/exposure'));
  $('exposureError').textContent='';$('exposureSaveState').textContent='Reset to saved device settings';
});
$('exposureForm').addEventListener('submit',async event=>{
  event.preventDefault();$('exposureSaveState').textContent='Applying…';$('exposureError').textContent='';
  setFormBusy('exposureForm',true);
  try{
    const requested=requestedExposure();
    const safeMax=Number(lastHealth?.exposure_safe_max_us)||8000;
    if(requested.manual_exposure_us>safeMax||requested.auto_max_exposure_us>safeMax)
      throw new Error(`Exposure must not exceed the live ${safeMax} µs trigger-period limit`);
    if(requested.auto_min_median>requested.auto_target_median||
       requested.auto_target_median>requested.auto_max_median)
      throw new Error('Auto target must be inside the median deadband');
    if(requested.auto_min_exposure_us>requested.auto_max_exposure_us||
       requested.auto_min_analogue_gain>requested.auto_max_analogue_gain)
      throw new Error('Auto minimums must not exceed maximums');
    const changed=!exposure||Object.entries(requested).some(([key,value])=>exposure[key]!==value);
    const baselineReloads=Number(lastHealth?.exposure_configuration_reloads)||0;
    exposure=await (await api('/api/v1/exposure',{method:'POST',
      headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();
    exposureFormDirty=false;showExposureConfig(exposure);
    exposurePending=changed?{mode:requested.mode,baselineReloads}:null;
    $('exposureSaveState').textContent='Saved · waiting for camera confirmation';
  }catch(error){$('exposureSaveState').textContent='';$('exposureError').textContent=error.message;}
  finally { setFormBusy('exposureForm',false); }
});

async function refreshHealth() {
  try {
    const health = await (await api('/api/v1/health')).json();
    lastHealth = health;
    healthReachable=true;lastHealthOkAt=Date.now();
    updateViewerAvailability();
    $('calibrationPresetId').value=health.profile_id||'';
    const now=performance.now();
    const depthPublished=depthPublicationCount(health);
    if (health.run_uuid===lastHealthRun && lastHealthPublished!==null && depthPublished>=lastHealthPublished && now>lastHealthAt) {
      const fps=1000*(depthPublished-lastHealthPublished)/(now-lastHealthAt);
      depthOutputRate=fps;
      setMeasurement('frameRate',fps.toFixed(1),'fps');
    } else { $('frameRate').textContent='—'; depthOutputRate=null; }
    // matcher_active is an instantaneous sample and can be false between frames.
    if(health.matcher_active===false&&!(depthOutputRate>0)){depthOutputRate=0;setMeasurement('frameRate','0.0','fps');}
    lastHealthRun=health.run_uuid||'';lastHealthPublished=depthPublished;lastHealthAt=now;
    const running=health.status==='running';
    setConnectionState(running?'Live':'Capture '+String(health.status||'unknown'),running?'ok':'warn');updateHealthAge();
    setFlowState('flowConnectionState','Secure session','complete');
    setFlowState('flowCaptureState',running ? 'Frames active' : String(health.status || 'Needs attention'),running ? 'complete' : 'attention');
    setMeasurement('captureTarget',health.capture_target_hz==null?null:health.capture_target_hz,'fps');
    $('outputDeliveryStats').textContent=health.publication_sequence_gaps==null?'Detailed sequence counters are unavailable from this runtime.':
      `Sensor-frame sequence gaps: L ${health.left_sensor_sequence_gaps??'—'} / R ${health.right_sensor_sequence_gaps??'—'} · publication sequence skips: ${health.publication_sequence_gaps} (includes intentional demand/cadence skips). These counters are not lost stereo pairs or browser/network loss rates.`;
    recordPerformanceSample(performanceModel,health,Date.now());
    recordSignalSample(signalModel,health,depthOutputRate,Date.now());
    renderPerformanceMonitor();
    updateLiveMetrics(health);
    const requestedStereoRevision=configurationRevisions.get('/api/v1/stereo')?.slice(1,-1);
    if(!algorithmFormDirty&&requestedStereoRevision){
      if(health.stereo_requested_revision===requestedStereoRevision&&health.stereo_configuration_error){
        $('algorithmSaveState').textContent='Saved · rejected by matcher';
        $('algorithmError').textContent=health.stereo_configuration_error;
      }else if(health.stereo_applied_revision===requestedStereoRevision){
        $('algorithmSaveState').textContent=`Applied · configuration epoch ${health.configuration_epoch}`;
      }else $('algorithmSaveState').textContent='Saved · waiting for depth processing';
      toneSaveStatus($('algorithmSaveState'));
    }
    activeStereoBackend=health.stereo_backend||'';
    updateActiveStereoLabel();
    renderCameraTelemetry(health);
    if(exposurePending){
      const reloaded=Number(health.exposure_configuration_reloads)>exposurePending.baselineReloads;
      if(reloaded&&health.exposure_mode===exposurePending.mode){
        $('exposureSaveState').textContent='Saved · exposure commands reloaded';exposurePending=null;
        toneSaveStatus($('exposureSaveState'));
      }
    }
    $('calibrationHash').textContent = health.calibration_sha256 ? health.calibration_sha256.slice(0,8) : 'none';
    $('calibrationHash').title=health.calibration_sha256 || 'No calibration loaded';
    renderCalibrationReadiness();
  } catch (_) {
    if(await refreshSetupStatus()){
      updateViewerAvailability(true);
      healthReachable=false;setConnectionState('Capture down','warn');
      $('connection').title=calibrationReadiness?.camera_service?.error||'Inspect capture service health separately from calibration.';
      $('frameRate').textContent='—';depthOutputRate=null;lastHealthPublished=null;
      setFlowState('flowConnectionState','Secure session','complete');setFlowState('flowCaptureState','Needs attention','attention');
      return;
    }
    healthReachable=false;updateViewerAvailability(true); setConnectionState('Offline','bad'); $('frameRate').textContent='—'; depthOutputRate=null; lastHealthPublished=null; performanceModel.stale=true; performanceModel.latest=null; renderPerformanceMonitor(); updateLiveMetrics(null); setFlowState('flowConnectionState','Waiting'); setFlowState('flowCaptureState','Waiting'); }
}

// Left and right values share one row; a mismatch beyond tolerance turns it amber.
function renderPair(id,left,right,unit,digits,tolerance){
  const value=$(id),row=value.closest('.pair-row');
  if(!Number.isFinite(left)||!Number.isFinite(right)){value.textContent='—';row?.classList.remove('mismatch');return;}
  const pair=document.createElement('span');pair.className='pair';
  const cell=(text,className)=>{const element=document.createElement('span');element.className=className;element.textContent=text;pair.append(element);};
  cell(left.toFixed(digits),'l');cell('','sep');cell(right.toFixed(digits),'r');cell(unit,'unit');
  const difference=Math.abs(left-right),mismatch=tolerance(left,right,difference);
  if(mismatch)cell(`Δ ${difference.toFixed(digits)} ${unit}`.trim(),'delta');
  value.replaceChildren(pair);row?.classList.toggle('mismatch',mismatch);
}
const EXPOSURE_STATE_LABELS={within_deadband:'Inside target band',awaiting_applied_controls:'Waiting for both cameras to report the command',applied_metadata_unavailable:'Holding · camera control metadata unavailable',settling:'Camera controls settling',waiting_interval:'Waiting for next sample',confirming_dark:'Confirming darker scene',confirming_bright:'Confirming brighter scene',adjusted:'Adjustment sent',at_limit_or_quantized:'At limit or below one step',auto_ready:'Auto ready'};
function renderCameraTelemetry(health){
  const automatic=health.exposure_mode==='auto';
  $('exposureActive').textContent=automatic?'Auto':'Manual';
  const safeExposure=Number(health.exposure_safe_max_us)||8000;
  const periodUs=Number(health.exposure_frame_period_us);
  for(const id of ['manualExposure','autoMinExposure','autoMaxExposure'])$(id).max=String(safeExposure);
  $('exposureTiming').textContent=Number.isFinite(periodUs)&&periodUs>0
    ?`At ${health.capture_target_hz??'—'} fps the trigger period is ${(periodUs/1000).toFixed(2)} ms; the live shutter limit is ${(safeExposure/1000).toFixed(2)} ms including a ${health.exposure_trigger_guard_us??'—'} µs guard. Exposure is the active-low XTR pulse: longer adds motion blur, gain adds noise.`
    :`The live shutter limit is ${(safeExposure/1000).toFixed(2)} ms.`;
  $('exposureRequested').textContent=health.requested_exposure_us==null?'—':`${health.requested_exposure_us} µs`;
  $('gainRequested').textContent=health.requested_analogue_gain==null?'—':`${health.requested_analogue_gain.toFixed(2)}×`;
  renderPair('exposureReported',Number(health.left_reported_exposure_us??NaN),Number(health.right_reported_exposure_us??NaN),'µs',0,(l,r,d)=>d>0.01*Math.max(l,r));
  renderPair('gainReported',Number(health.left_reported_analogue_gain??NaN),Number(health.right_reported_analogue_gain??NaN),'×',2,(l,r,d)=>d>0.02);
  const leftMedian=health.metered_left_median,rightMedian=health.metered_right_median;
  if(automatic&&leftMedian!=null)renderPair('exposureMedian',Number(leftMedian),Number(rightMedian),'luma',0,()=>false);
  else {$('exposureMedian').textContent=automatic?'—':'Off';$('exposureMedian').closest('.pair-row')?.classList.remove('mismatch');}
  const stable=health.exposure_last_reason==='highlight_compromise'?'Held · highlight/shadow compromise':'Held · monitoring scene changes';
  const stateText=health.exposure_last_error||(health.exposure_controller_state==='stable'?stable:EXPOSURE_STATE_LABELS[health.exposure_controller_state])||health.exposure_last_reason||'No adjustment needed';
  $('exposureReason').textContent=automatic?stateText:'Manual values held constant';
}

function setSampleCanvasLive(id, live) { $(id).closest('.sample-canvas')?.classList.toggle('live', live); }
function updateViewerAvailability(disconnected=false) {
  for(const id of ['encodedCanvas','calibrationCanvas']){const box=sampleCanvasBox(id);if(box?.dataset.frameSource&&encoding?.source&&box.dataset.frameSource!==encoding.source)dropStalePicture(id);}
  const blocked=capabilities?.connection?.encoded_products_permitted===false;
  const waiting=hasStalePicture('encodedCanvas')?'Last picture · waiting for the next frame':'Waiting for compressed preview.';
  const state=disconnected?'Disconnected · waiting for device':viewerPaused?'Paused · this browser released its preview demand.':blocked?'Compressed preview blocked by device delivery policy':encoding?.mode==='raw'?'Shared encoder paused globally. Enable encoded output in System → Preview encoder to receive pictures.':encodedFrameAt?'Compressed preview received':waiting;
  $('viewerEmptyState').textContent=state;$('encodedEmptyState').textContent=state;
  $('viewerPause').textContent=viewerPaused?'Resume preview':'Pause preview';$('calibrationPause').textContent=calibrationPaused?'Resume preview':'Pause preview';
  $('calibrationPreviewEmpty').textContent=disconnected?'Disconnected · waiting for device':calibrationPaused?'Positioning preview paused':encoding?.mode==='raw'?'Shared encoder paused globally':hasStalePicture('calibrationCanvas')?'Last picture · waiting for the next frame':'Waiting for compressed preview';
  if(disconnected||viewerPaused||blocked||encoding?.mode==='raw')setSampleCanvasLive('encodedCanvas',false);
  if(disconnected||calibrationPaused||blocked||encoding?.mode==='raw')setSampleCanvasLive('calibrationCanvas',false);
  const activity=lastHealth;
  $('sharedEncoderActivity').textContent=typeof activity?.encoding_active==='boolean'?`Shared encoder: ${activity.encoding_active?'active':'idle'} · aggregate requested preview rate ${activity.preview_demand_cadence_hz??'unknown'} frames/s. ${viewerPaused?'This browser is paused; other clients may keep it active.':'Other encoded clients have independent demand.'}`:'Shared encoder activity unavailable';
  $('calibrationEncoderActivity').textContent=typeof activity?.encoding_active==='boolean'?`Shared encoder: ${activity.encoding_active?'active':'idle'} · aggregate requested preview rate ${activity.preview_demand_cadence_hz??'unknown'} frames/s. ${calibrationPaused?'This positioning preview is paused; other clients may keep it active.':'Other encoded clients have independent demand.'}`:'Shared encoder activity unavailable';
}
// A canvas keeps its last picture (dimmed) while waiting for the next frame,
// unless the shared source changed so the old picture no longer applies.
function sampleCanvasBox(id){return $(id)?.closest?.('.sample-canvas')||null;}
function dropStalePicture(id){const box=sampleCanvasBox(id);if(box){box.classList.remove('has-frame');delete box.dataset.frameSource;}}
function hasStalePicture(id){const box=sampleCanvasBox(id);return Boolean(box?.classList.contains('has-frame')&&!box.classList.contains('live'));}
function recordReceiving(kind,label){
  const now=Date.now();receivingTimes.push(now);receivingTimes=receivingTimes.filter(t=>t>=now-5000);outputReception={kind,label,at:now};
  $('viewerReceiving').textContent=`Receiving: ${label}`;
  const rate=receivingTimes.length>1?(receivingTimes.length-1)*1000/(now-receivingTimes[0]):null;
  $('viewerRate').textContent=`Requested: ${previewCadence} frames/s · Receiving: ${rate===null?'measuring':rate.toFixed(1)+' frames/s'}`;
}
function receivingStatus(){
  if(viewerPaused)return 'Preview paused · this browser';
  if(capabilities?.connection?.encoded_products_permitted===false)return 'Blocked · '+(capabilities.connection.encoded_product_policy_reason||'compressed delivery unavailable');
  if(!encodedPreviewPage())return 'Preview idle · no browser demand';
  if(encoding?.mode==='raw')return 'Shared encoder paused globally';
  if(!outputReception)return 'Waiting for compressed picture';
  return Date.now()-outputReception.at>Math.max(2500,3000/previewCadence)?`Stale · last received ${outputReception.label}`:`Receiving: ${outputReception.label}`;
}
function canvasVisible(canvas) { return !document.hidden && !!canvas.closest('.page.active') && !canvas.closest('[hidden]') && !canvas.closest('details:not([open])'); }
function socketUrl(path) { return `${location.protocol==='https:'?'wss':'ws'}://${location.host}${path}`; }
function parseEncoded(buffer) { return window.NuvoFrameCodec.parseEncoded(buffer); }
function resetEncodedDecoder() {
  if(decoder){try{decoder.close()}catch(_){}}
  decoder=null;decoderCodec='';encodedLastSequence=0;encodedWaitingForKeyframe=true;encodedMetadata.clear();
}
function ensureDecoder(codec,width,height,generation) {
  if(!('VideoDecoder' in window))throw new Error('This browser cannot preview H.264; the network stream remains available');
  const key=`${codec}:${width}x${height}`;
  if(decoder&&decoder.state!=='closed'&&decoderCodec===key)return decoder;
  if(decoder){try{decoder.close()}catch(_){}}
  decoder=null;decoderCodec=key;encodedWaitingForKeyframe=true;
  encodedMetadata.clear();
  const activeDecoder=new VideoDecoder({output:video=>{
    const presentation=encodedMetadata.get(video.timestamp);
    if(generation!==encodedGeneration||decoder!==activeDecoder){video.close();return;}
    encodedMetadata.delete(video.timestamp);
    if(!presentation||presentation.arrival<encodedLastPresented||!encodedFrameMatchesConfiguration(presentation.metadata)){video.close();return;}
    encodedLastPresented=presentation.arrival;
    drawEncodedSource(video,video.displayWidth,video.displayHeight,presentation.metadata,presentation.payloadBytes);video.close();
  },error:error=>{
    if(generation!==encodedGeneration||decoder!==activeDecoder)return;
    encodedWaitingForKeyframe=true;$('previewNotice').textContent=`Decoder resynchronizing: ${error.message}`;
  }});
  decoder=activeDecoder;
  decoder.configure({codec,codedWidth:width,codedHeight:height,optimizeForLatency:true,hardwareAcceleration:'prefer-hardware'});
  return decoder;
}
function drawEncodedSource(source,width,height,metadata,payloadBytes){
  const canvases=[];
  if(selectedPage==='monitor'&&!viewerPaused)canvases.push($('encodedCanvas'));
  if(selectedPage==='calibrate'&&!calibrationPaused)canvases.push($('calibrationCanvas'));
  const mapping=canvases.length?window.NuvoFrameCodec.previewValueMapping(metadata):null;
  for(const canvas of canvases){
    if(!canvasVisible(canvas))continue;
    const context=window.NuvoFrameCodec.prepareCanvas(canvas,width,height).context;
    canvas.parentElement?.style?.setProperty('--ar',String(width/height));
    if(mapping&&canvas.id==='encodedCanvas'){
      const coloured=window.NuvoFrameCodec.colouriseSource?.(source,width,height,viewPreferences.colourMap,mapping);
      if(coloured){context.drawImage(coloured,0,0);continue;}
      context.drawImage(source,0,0);
      if(context.getImageData){
        const image=context.getImageData(0,0,width,height);
        context.putImageData(window.NuvoFrameCodec.colourise(image,viewPreferences.colourMap,mapping),0,0);
      }
    }else{
      context.drawImage(source,0,0);
    }
  }
  encodedFrameAt=Date.now();$('encodedAge').textContent='Updated now';
  for(const canvas of canvases){setSampleCanvasLive(canvas.id,true);const box=canvas.closest('.sample-canvas');if(box&&canvasVisible(canvas)){box.classList.add('has-frame');box.dataset.frameSource=metadata?.source||'';}}
  if(metadata&&selectedPage==='monitor'){
    const numeric=['depth','disparity'].includes(metadata.source);
    const label=`${metadata.codec.toUpperCase()} picture · ${metadata.source.replaceAll('_',' ')}${numeric?' visualization':''} · ${width} × ${height}`;
    recordReceiving('picture',label);
    $('viewerSource').textContent=numeric?'Compressed 8-bit visualization, coloured in this browser · numeric measurement unavailable':'Compressed ISP/processed camera picture · one shared device encoder';
    $('viewerEmptyState').textContent='Compressed preview received';
    const changed=lastPreviewMetadata?.source!==metadata.source||lastPreviewMetadata?.height!==metadata.height||lastPreviewMetadata?.value_at_max_code!==metadata.value_at_max_code;
    lastPreviewMetadata=metadata;if(changed)updateViewOverlays();
  }
  $('encodedSequence').textContent=`Frame ${metadata.capture_sequence}`;
  $('encodedSize').textContent=`${(payloadBytes/1024).toFixed(1)} KiB`;
  $('encodedLatency').textContent=Number.isFinite(metadata.total_ms)?`Preview pipeline ${metadata.total_ms.toFixed(1)} ms`:`Encode only ${metadata.encode_ms.toFixed(1)} ms`;
  $('encodedLatency').title=Number.isFinite(metadata.total_ms)?`Preparation ${metadata.preparation_ms.toFixed(1)} ms · queue ${metadata.queue_ms.toFixed(1)} ms · encode ${metadata.encode_ms.toFixed(1)} ms. Excludes camera exposure, transport and display.`:'Encode only; excludes preview preparation, queueing, transport and display.';
  const actualFormat=`${metadata.codec.toUpperCase()} · ${metadata.source.replaceAll('_',' ')}${['depth','disparity'].includes(metadata.source)?' visualization':''} · ${metadata.width} × ${metadata.height}`;
  if(selectedPage==='monitor')$('encodedFormat').textContent=actualFormat;
  if(selectedPage==='calibrate'){
    $('calibrationPreviewSideLabel').textContent=actualFormat;
    if(typeof onCalibrationPreviewFrame==='function')onCalibrationPreviewFrame(metadata);
  }
  $('encodingError').textContent='';$('previewNotice').textContent='';
  if(encodingPreviewPending){
    encodingPreviewPending=false;
    if(!encodingFormDirty)$('encodingSaveState').textContent='Saved · preview available';
    if(!pictureQualityDirty&&$('pictureQualityState').textContent.startsWith('Saved device-wide'))$('pictureQualityState').textContent='Saved device-wide · picture received with these settings';
  }
}
async function renderEncoded(frame,generation,arrival) {
  const {metadata,payload}=frame;
  if(generation!==encodedGeneration||!encodedFrameMatchesConfiguration(metadata))return;
  if(metadata.codec==='jpeg'){
    const bitmap=await createImageBitmap(new Blob([payload],{type:'image/jpeg'}));
    if(generation!==encodedGeneration||!encodedFrameMatchesConfiguration(metadata)||arrival<encodedLastPresented){bitmap.close();return}
    encodedLastPresented=arrival;drawEncodedSource(bitmap,bitmap.width,bitmap.height,metadata,payload.byteLength);bitmap.close();
  }else{
    // Latest-frame delivery intentionally skips frames. Independent keyframes
    // carry everything needed to decode the next image without reconfiguration.
    if(encodedLastSequence&&frame.streamSequence!==encodedLastSequence+1&&!metadata.keyframe)resetEncodedDecoder();
    encodedLastSequence=frame.streamSequence;
    const activeDecoder=ensureDecoder(metadata.codec_string,metadata.width,metadata.height,generation);
    if(activeDecoder.decodeQueueSize>=2){if(!metadata.keyframe)encodedWaitingForKeyframe=true;return;}
    if(encodedWaitingForKeyframe&&!metadata.keyframe){
      $('previewNotice').textContent='Stream resynchronizing at the next keyframe';
      return;
    }
    try{
      const timestamp=Math.max(0,Math.floor(metadata.capture_time_ns/1000));
      if(encodedMetadata.size>=4)encodedMetadata.delete(encodedMetadata.keys().next().value);encodedMetadata.set(timestamp,{metadata,payloadBytes:payload.byteLength,arrival});
      activeDecoder.decode(new EncodedVideoChunk({type:metadata.keyframe?'key':'delta',timestamp,data:payload}));
      encodedWaitingForKeyframe=false;
    }catch(error){resetEncodedDecoder();throw error}
  }

}
async function queueEncoded(frame,generation,arrival){
  if(generation!==encodedGeneration)return;
  if(frame.metadata.codec!=='jpeg')return renderEncoded(frame,generation,arrival);
  pendingJpeg={frame,generation,arrival};
  if(jpegDecodeBusy)return;
  jpegDecodeBusy=true;
  try{
    while(pendingJpeg){const next=pendingJpeg;pendingJpeg=null;try{await renderEncoded(next.frame,next.generation,next.arrival);}catch(error){if(next.generation===encodedGeneration)$('encodingError').textContent=error.message;}}
  }finally{jpegDecodeBusy=false;}
}
async function pollEncoded(generation,token=encodedPollToken) {
  if(!encodedPolling||token!==encodedPollToken||generation!==encodedGeneration||!encodedPreviewPage())return;
  const started=Date.now();
  try{
    const frame=parseEncoded(await (await api(`/api/v1/encoded/latest?cadence_hz=${previewCadence}`)).arrayBuffer());
    if(token===encodedPollToken&&encodedPolling)await queueEncoded(frame,generation,++encodedArrival);
  }
  catch(error){if(generation===encodedGeneration&&token===encodedPollToken&&encodedPolling){$('encodingError').textContent=error.message;}}
  if(generation===encodedGeneration&&token===encodedPollToken&&encodedPolling)setTimeout(()=>pollEncoded(generation,token),Math.max(0,1000/previewCadence-(Date.now()-started)));
}
function encodedPreviewPage(){return pageActive&&!document.hidden&&capabilities?.connection?.encoded_products_permitted!==false&&(selectedPage==='calibrate'&&!calibrationPaused&&previewVisible.calibration||selectedPage==='monitor'&&!viewerPaused&&previewVisible.viewer);}
function startEncodedViewer(){
  if(encodedSocket||!encodedPreviewPage()||!encoding||encoding.mode==='raw')return;
  const generation=encodedGeneration, socket=new WebSocket(socketUrl(`/api/v1/encoded/stream?cadence_hz=${previewCadence}`));
  encodedSocket=socket;socket.binaryType='arraybuffer';
  socket.onopen=()=>{if(generation===encodedGeneration&&socket===encodedSocket){encodedPolling=false;++encodedPollToken;}};
  socket.onmessage=event=>{if(generation!==encodedGeneration||socket!==encodedSocket)return;try{queueEncoded(parseEncoded(event.data),generation,++encodedArrival).catch(error=>{$('encodingError').textContent=error.message});encodedRetryDelay=1000;}catch(error){$('encodingError').textContent=error.message}};
  socket.onclose=()=>{
    if(generation!==encodedGeneration||socket!==encodedSocket)return;
    encodedSocket=null;outputReception=null;encodedFrameAt=0;pendingJpeg=null;encodedLastPresented=++encodedArrival;resetEncodedDecoder();
    setSampleCanvasLive('encodedCanvas',false);setSampleCanvasLive('calibrationCanvas',false);
    updateViewerAvailability();$('viewerReceiving').textContent=receivingStatus();
    if(!encodedPreviewPage()||!encoding||encoding.mode==='raw')return;
    $('previewNotice').textContent='Reconnecting automatically · showing the last picture meanwhile';
    if(!encodedPolling){encodedPolling=true;pollEncoded(generation,++encodedPollToken);}
    encodedRetryTimer=setTimeout(()=>{encodedRetryTimer=null;if(generation===encodedGeneration)startEncodedViewer();},encodedRetryDelay);
    encodedRetryDelay=Math.min(15000,encodedRetryDelay*2);
  };
}
function restartStreams(){
  ++encodedGeneration;encodedArrival=0;encodedLastPresented=0;pendingJpeg=null;
  clearTimeout(encodedRetryTimer);encodedRetryTimer=null;encodedRetryDelay=1000;++encodedPollToken;encodedPolling=false;
  if(encodedSocket){const value=encodedSocket;encodedSocket=null;value.onmessage=null;value.onclose=null;value.onerror=null;value.close();}
  resetEncodedDecoder();outputReception=null;receivingTimes=[];encodedFrameAt=0;$('previewNotice').textContent='';
  for(const id of ['encodedCanvas','calibrationCanvas'])setSampleCanvasLive(id,false);
  $('encodedSequence').textContent='Frame —';$('encodedSize').textContent='—';$('encodedLatency').textContent='—';$('encodedAge').textContent='Waiting';
  updateViewerAvailability();$('viewerReceiving').textContent=receivingStatus();startEncodedViewer();
  if(typeof syncCalibrationDetect==='function')syncCalibrationDetect();
}

const CALIBRATION_SESSION_KEY='nuvo-calibration-session';

async function calibrationOperation(path,body={}){
  const envelope=await (await api(path,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)})).json();
  if(envelope.status!=='ok'||!envelope.result)throw new Error(envelope.error||'Calibration operation failed');
  return envelope.result;
}

function calibrationProfileId(health){
  if(typeof health?.profile_id!=='string'||!/^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$/.test(health.profile_id))
    throw new Error('The active capture profile is not available yet; wait for a live frame');
  return health.profile_id;
}

function calibrationConfiguration(){
  if(!lastHealth?.device_uuid||!lastHealth?.left_camera_id||!lastHealth?.right_camera_id)
    throw new Error('Camera identities are not available yet; wait for a live frame');
  const rates=$('calibrationRates').value.split(',').map(value=>Number(value.trim())).filter(value=>Number.isFinite(value));
  if(!rates.length||new Set(rates).size!==rates.length||rates.some(value=>value<=0||value>240))
    throw new Error('Enter unique frame rates between 0 and 240 Hz');
  const squareMm=Number($('charucoSquareMm').value),markerMm=Number($('charucoMarkerMm').value);
  if(markerMm>=squareMm)throw new Error('Marker size must be smaller than square size');
  const maximumCorners=(Number($('charucoSquaresX').value)-1)*(Number($('charucoSquaresY').value)-1);
  if(Number($('calibrationMinimumCorners').value)>maximumCorners)
    throw new Error(`This board has at most ${maximumCorners} ChArUco corners`);
  return {schema_version:1,
    identity:{unit_id:lastHealth.device_uuid,left_camera_id:lastHealth.left_camera_id,right_camera_id:lastHealth.right_camera_id},
    profile:{preset_id:calibrationProfileId(lastHealth),sensor_mode:$('calibrationSensorMode').value.trim(),
      image_width:Number($('calibrationWidth').value),image_height:Number($('calibrationHeight').value),
      frame_rates_hz:rates,baseline_m:Number($('calibrationBaseline').value)/1000},
    target:{type:'charuco',squares_x:Number($('charucoSquaresX').value),squares_y:Number($('charucoSquaresY').value),
      square_m:squareMm/1000,marker_m:markerMm/1000,dictionary:$('charucoDictionary').value},
    thresholds:{minimum_pairs:Number($('calibrationMinimumPairs').value),minimum_shared_corners:Number($('calibrationMinimumCorners').value),
      maximum_rms_px:Number($('calibrationMaximumRms').value),maximum_epipolar_p95_px:Number($('calibrationMaximumEpipolar').value),
      baseline_tolerance_m:Number($('calibrationBaselineTolerance').value)/1000,minimum_coverage:Number($('calibrationMinimumCoverage').value)}};
}

function calibrationStep(state){
  if(['passed','failed','active'].includes(state))return 'solve';
  if(state==='ready'||state==='collecting'||state==='solving')return state==='solving'?'solve':'capture';
  return 'setup';
}

function calibrationCoverageCells(status){
  if(Array.isArray(status.coverage?.occupied_cell_indices)){
    return new Set(status.coverage.occupied_cell_indices.filter(cell=>Number.isInteger(cell)&&cell>=0&&cell<9));
  }
  const occupied=new Set();
  for(const item of status.captures||[]){
    const metric=item.accepted&&item.quality?.left;
    if(metric)occupied.add(Math.min(2,Math.floor(metric.center_y*3))*3+Math.min(2,Math.floor(metric.center_x*3)));
  }
  return occupied;
}

const CALIBRATION_CORNER_LABELS=['TL','TR','BL','BR'];
const CALIBRATION_CORNER_NAMES=['top-left (TL)','top-right (TR)','bottom-left (BL)','bottom-right (BR)'];
const CALIBRATION_CELL_NAMES=['top-left','top-centre','top-right','middle-left','centre','middle-right','bottom-left','bottom-centre','bottom-right'];
const CALIBRATION_DEFAULT_BOX={width_fraction:0.18,height_fraction:0.19,target_corners:8};

function calibrationCornerSpec(status){
  const box=status?.coverage?.corner_box;
  const width=Number(box?.width_fraction),height=Number(box?.height_fraction),target=Number(box?.target_corners);
  return {
    width_fraction:Number.isFinite(width)&&width>0&&width<0.5?width:CALIBRATION_DEFAULT_BOX.width_fraction,
    height_fraction:Number.isFinite(height)&&height>0&&height<0.5?height:CALIBRATION_DEFAULT_BOX.height_fraction,
    target_corners:Number.isInteger(target)&&target>0?target:CALIBRATION_DEFAULT_BOX.target_corners
  };
}
function calibrationCornerCounts(status){
  const spec=calibrationCornerSpec(status);
  const normalize=list=>Array.isArray(list)&&list.length===4?list.map(v=>Math.max(0,Math.trunc(Number(v)||0))):[0,0,0,0];
  const left=normalize(status?.coverage?.corner_counts_left),right=normalize(status?.coverage?.corner_counts_right);
  const met=left.filter(n=>n>=spec.target_corners).length+right.filter(n=>n>=spec.target_corners).length;
  return {left,right,target:spec.target_corners,met};
}
function calibrationTargetsMet(status,minCoverage){
  if(!status)return false;
  return status.accepted_pairs>=status.required_pairs&&(status.coverage?.score||0)>=minCoverage&&calibrationCornerCounts(status).met===8;
}
function calibrationCanSolve(status,minCoverage){
  if(!status)return false;
  return status.accepted_pairs>=status.required_pairs&&(status.coverage?.score||0)>=minCoverage&&!['solving','activating','active'].includes(status.state);
}
function calibrationCornerMotionPx(previous,current){
  if(!previous||!current||current.capture_sequence===previous.capture_sequence)return null;
  const diffs=[];
  for(const key of ['left_corners','right_corners']){
    const before=previous[key],after=current[key];
    if(!Array.isArray(before)||!Array.isArray(after))continue;
    const map=new Map();
    for(const entry of before)if(Array.isArray(entry)&&entry.length>=3)map.set(entry[0],entry);
    for(const entry of after){
      if(!Array.isArray(entry)||entry.length<3)continue;
      const prior=map.get(entry[0]);
      if(prior)diffs.push(Math.hypot(entry[1]-prior[1],entry[2]-prior[2]));
    }
  }
  if(diffs.length<4)return null;
  diffs.sort((a,b)=>a-b);
  return diffs[Math.floor((diffs.length-1)*0.75)];
}
function calibrationNextPoseHint(status,minCoverage){
  if(!status)return {ready:false,text:''};
  const corners=calibrationCornerCounts(status);
  let bestCorner=-1,bestScore=Infinity,bestMin=Infinity;
  for(let index=0;index<4;index++){
    const low=Math.min(corners.left[index],corners.right[index]);
    if(low>=corners.target)continue;
    const sum=corners.left[index]+corners.right[index];
    if(sum<bestScore||(sum===bestScore&&low<bestMin)){bestCorner=index;bestScore=sum;bestMin=low;}
  }
  if(bestCorner>=0){
    return {ready:false,text:`Next: place board in ${CALIBRATION_CORNER_NAMES[bestCorner]} corner · L ${corners.left[bestCorner]}/${corners.target} │ R ${corners.right[bestCorner]}/${corners.target}`};
  }
  const bands=new Set(Array.isArray(status.coverage?.size_bands)?status.coverage.size_bands:[]);
  for(const [band,prompt] of [['near','move closer for a near pose'],['far','step back for a far pose'],['mid','capture a mid-range pose']]){
    if(!bands.has(band))return {ready:false,text:`Next: ${prompt}`};
  }
  const occupied=calibrationCoverageCells(status);
  for(let cell=0;cell<9;cell++){
    if(!occupied.has(cell))return {ready:false,text:`Next: cover the ${CALIBRATION_CELL_NAMES[cell]} region`};
  }
  if(status.accepted_pairs<status.required_pairs){
    return {ready:false,text:`Next: vary board tilt and position (${status.accepted_pairs} / ${status.required_pairs} pairs)`};
  }
  if((status.coverage?.score||0)<minCoverage){
    return {ready:false,text:`Next: add varied poses to reach ${Math.round(minCoverage*100)}% coverage`};
  }
  return {ready:true,text:'All 8 corners and coverage targets met · ready to solve'};
}
function calibrationConvexHull(points){
  if(points.length<3)return points;
  const sorted=[...points].sort((a,b)=>a[0]-b[0]||a[1]-b[1]);
  const cross=(o,a,b)=>(a[0]-o[0])*(b[1]-o[1])-(a[1]-o[1])*(b[0]-o[0]);
  const lower=[],upper=[];
  for(const point of sorted){while(lower.length>=2&&cross(lower.at(-2),lower.at(-1),point)<=0)lower.pop();lower.push(point);}
  for(let index=sorted.length-1;index>=0;index--){const point=sorted[index];while(upper.length>=2&&cross(upper.at(-2),upper.at(-1),point)<=0)upper.pop();upper.push(point);}
  lower.pop();upper.pop();return lower.concat(upper);
}

function setCalibrationAutoCapture(enabled){
  calibrationAutoCapture=Boolean(enabled)&&!calibrationDetectUnsupported;
  const button=$('calibrationAutoToggle');
  button.setAttribute('aria-pressed',String(calibrationAutoCapture));
  button.textContent=calibrationAutoCapture?'Auto-capture: on':'Auto-capture: off';
  button.disabled=calibrationDetectUnsupported||!calibrationSession||['solving','activating','active'].includes(calibrationSession?.state);
  button.title=calibrationDetectUnsupported?'Live ChArUco detection unavailable on this runtime':'Automatically capture once the board is valid and held steady';
  if(!calibrationAutoCapture)resetCalibrationHold();
}
function playCalibrationChime(accepted){
  if(!$('calibrationChime')?.checked)return;
  try{
    const AudioCtor=window.AudioContext||window.webkitAudioContext;if(!AudioCtor)return;
    if(!calibrationAudioContext)calibrationAudioContext=new AudioCtor();
    if(calibrationAudioContext.state==='suspended')calibrationAudioContext.resume().catch(()=>{});
    const now=calibrationAudioContext.currentTime,osc=calibrationAudioContext.createOscillator(),gain=calibrationAudioContext.createGain();
    osc.type='sine';osc.connect(gain);gain.connect(calibrationAudioContext.destination);
    if(accepted){
      osc.frequency.setValueAtTime(880,now);osc.frequency.setValueAtTime(1174.66,now+0.055);
      gain.gain.setValueAtTime(0.08,now);gain.gain.exponentialRampToValueAtTime(0.0001,now+0.15);
      osc.start(now);osc.stop(now+0.16);
    }else{
      osc.frequency.setValueAtTime(330,now);osc.frequency.setValueAtTime(247,now+0.07);
      gain.gain.setValueAtTime(0.06,now);gain.gain.exponentialRampToValueAtTime(0.0001,now+0.17);
      osc.start(now);osc.stop(now+0.18);
    }
  }catch(_){}
}
const SIDE_BY_SIDE_SOURCES=new Set(['raw_stereo','rectified_stereo','rectified_stereo_rgb']);
const MEASUREMENT_SOURCES=new Set(['disparity','depth']);
function updateCalibrationSourceHint(){
  const hint=$('calibrationSourceHint');
  const source=lastCalibrationSource||encoding?.source||'';
  const active=Boolean(encoding)&&source!=='raw_stereo';
  hint.hidden=!active;
  if(active)hint.textContent=MEASUREMENT_SOURCES.has(source)
    ?`Showing the shared ${source} visualization, not a camera picture. Choose Raw stereo · mono (L + R) in View and apply it to position the board.`
    :`Showing ${source.replaceAll('_',' ')}. Choose Raw stereo · mono (L + R) in View and apply it to see both cameras side by side.`;
  updateCalibrationGuide(source);
}
// The generic guide splits only for side-by-side pictures, and says so when
// the shared picture is a measurement view rather than a camera view.
function updateCalibrationGuide(source){
  const guide=$('calibrationTargetGuide');
  guide.classList.toggle('split',SIDE_BY_SIDE_SOURCES.has(source));
  guide.classList.toggle('measurement',MEASUREMENT_SOURCES.has(source));
  guide.querySelector('span').textContent=MEASUREMENT_SOURCES.has(source)?'Measurement view · apply a camera source to position the board'
    :SIDE_BY_SIDE_SOURCES.has(source)?'Keep the whole board visible in both halves':'Keep the whole board visible';
}
function onCalibrationPreviewFrame(metadata){
  const source=metadata?.source||'';
  if(source!==lastCalibrationSource){lastCalibrationSource=source;updateCalibrationSourceHint();}
  drawCalibrationOverlay();
}
function calibrationDetectActive(){
  return pageActive&&!document.hidden&&selectedPage==='calibrate'&&!calibrationPaused&&previewVisible.calibration&&
    Boolean(calibrationSession)&&!['solving','activating','active'].includes(calibrationSession.state)&&
    !calibrationCaptureBusy&&!calibrationDetectUnsupported;
}
function resetCalibrationHold(){
  calibrationHoldStartMs=null;calibrationHoldFraction=0;calibrationMotionPx=null;
  updateCalibrationHoldUi();
}
function updateCalibrationHoldUi(){
  const bar=$('calibrationHoldBar'),fill=$('calibrationHoldFill'),summary=$('calibrationDetectSummary');
  const fresh=calibrationDetect&&Date.now()-calibrationDetectAt<=CALIBRATION_DETECT_STALE_MS;
  const showBar=fresh&&calibrationAutoCapture&&calibrationHoldFraction>0;
  bar.hidden=!showBar;fill.style.width=`${Math.round(calibrationHoldFraction*100)}%`;
  if(!calibrationSession){summary.textContent='';summary.className='detect-summary';return;}
  if(calibrationDetectUnsupported){summary.textContent='Live overlay unavailable';summary.className='detect-summary';return;}
  if(!fresh){summary.textContent=calibrationCaptureBusy?'Capturing raw pair…':'Waiting for live detection';summary.className='detect-summary';return;}
  const d=calibrationDetect,minReq=d.minimum_shared_corners||12;
  if(d.ready_to_capture){
    const moving=calibrationMotionPx!==null&&calibrationMotionPx>CALIBRATION_STEADY_MAX_PX;
    if(moving){summary.textContent=`Shared ${d.common_corners}/${minReq} · moving ${calibrationMotionPx.toFixed(1)} px`;summary.className='detect-summary warn';}
    else if(calibrationAutoCapture&&calibrationHoldFraction>0){summary.textContent=`Shared ${d.common_corners}/${minReq} · hold ${Math.round(calibrationHoldFraction*100)}%${calibrationMotionPx===null?'':` · Δ ${calibrationMotionPx.toFixed(1)} px`}`;summary.className='detect-summary ready';}
    else{summary.textContent=`Shared ${d.common_corners}/${minReq} · ready to capture`;summary.className='detect-summary ready';}
  }else{
    const reason=d.duplicate?'duplicate pose · move board':d.reasons?.[0]||'show board to both cameras';
    summary.textContent=`Shared ${d.common_corners}/${minReq} · ${reason}`;summary.className='detect-summary warn';
  }
}
function stopCalibrationDetect(){
  ++calibrationDetectToken;clearTimeout(calibrationDetectTimer);calibrationDetectTimer=null;calibrationDetectInFlight=false;resetCalibrationHold();
}
function syncCalibrationDetect(){
  if(!calibrationDetectActive()){stopCalibrationDetect();drawCalibrationOverlay();return;}
  if(calibrationDetectTimer!==null||calibrationDetectInFlight)return;
  pollCalibrationDetect(++calibrationDetectToken);
}
async function pollCalibrationDetect(token){
  calibrationDetectTimer=null;
  if(token!==calibrationDetectToken||!calibrationDetectActive())return;
  calibrationDetectInFlight=true;
  const started=Date.now(),sessionId=calibrationSession.session_id;
  let nextDelay=CALIBRATION_DETECT_INTERVAL_MS;
  try{
    const envelope=await (await api(`/api/v1/calibration/detect?session=${encodeURIComponent(sessionId)}`)).json();
    if(token!==calibrationDetectToken||!calibrationDetectActive()||calibrationSession?.session_id!==sessionId)return;
    if(envelope.status==='ok'&&envelope.result){
      const next=envelope.result;
      const motion=calibrationCornerMotionPx(calibrationDetect,next);
      calibrationPrevDetect=calibrationDetect;calibrationDetect=next;calibrationDetectAt=Date.now();
      if(motion!==null)calibrationMotionPx=motion;
      const now=Date.now();
      if(next.ready_to_capture&&motion!==null&&motion<=CALIBRATION_STEADY_MAX_PX&&now>=calibrationCooldownUntil){
        const sampleMs=Number.isFinite(next.capture_time_ns)?next.capture_time_ns/1e6:now;
        if(calibrationHoldStartMs===null)calibrationHoldStartMs=sampleMs;
        const elapsed=Math.max(0,sampleMs-calibrationHoldStartMs);
        calibrationHoldFraction=Math.min(1,elapsed/CALIBRATION_HOLD_MS);
      }else if(!next.ready_to_capture||(motion!==null&&motion>CALIBRATION_STEADY_MAX_PX)||now<calibrationCooldownUntil){
        calibrationHoldStartMs=null;calibrationHoldFraction=0;
      }
      updateCalibrationHoldUi();drawCalibrationOverlay();
      if(calibrationAutoCapture&&calibrationHoldFraction>=1&&!calibrationCaptureBusy&&now>=calibrationCooldownUntil){
        calibrationDetectInFlight=false;resetCalibrationHold();runCalibrationCapture('auto');return;
      }
    }
  }catch(error){
    if(token!==calibrationDetectToken)return;
    if(error.status===404||error.status===501){
      calibrationDetectUnsupported=true;setCalibrationAutoCapture(false);updateCalibrationHoldUi();drawCalibrationOverlay();return;
    }
    if(error.status===400){stopCalibrationDetect();updateCalibrationHoldUi();drawCalibrationOverlay();return;}
    nextDelay=1000;
  }finally{
    if(token===calibrationDetectToken)calibrationDetectInFlight=false;
  }
  if(token===calibrationDetectToken&&calibrationDetectActive()){
    calibrationDetectTimer=setTimeout(()=>pollCalibrationDetect(token),Math.max(25,nextDelay-(Date.now()-started)));
  }
}
function drawCalibrationOverlay(){
  const canvas=$('calibrationOverlay');if(!canvas)return;
  const ctx=canvas.getContext('2d');if(!ctx)return;
  const source=lastCalibrationSource||encoding?.source||$('calibrationPreviewSide').value;
  const isStereo=source==='raw_stereo'||source==='rectified_stereo'||source==='rectified_stereo_rgb';
  const rightOnly=!isStereo&&source.startsWith('right_');
  const sensorW=Number(calibrationDetect?.width)||Number(lastHealth?.image_width)||728;
  const sensorH=Number(calibrationDetect?.height)||Number(lastHealth?.image_height)||544;
  const width=isStereo?sensorW*2:sensorW,height=sensorH;
  if(canvas.width!==width)canvas.width=width;
  if(canvas.height!==height)canvas.height=height;
  ctx.clearRect(0,0,width,height);
  if(!calibrationSession)return;
  const fresh=calibrationDetect&&Date.now()-calibrationDetectAt<=CALIBRATION_DETECT_STALE_MS;
  const detect=fresh?calibrationDetect:null;
  const spec=calibrationCornerSpec(calibrationSession),counts=calibrationCornerCounts(calibrationSession);
  const bw=sensorW*spec.width_fraction,bh=sensorH*spec.height_fraction;
  const okColor='#5fc08a',warnColor='#e0a84a',monoColor='#7fa8d4';
  ctx.font='600 12px ui-monospace, Consolas, monospace';
  if(isStereo){
    ctx.strokeStyle='rgba(255,255,255,0.28)';ctx.lineWidth=1;
    ctx.beginPath();ctx.moveTo(sensorW+0.5,0);ctx.lineTo(sensorW+0.5,height);ctx.stroke();
  }
  const eyes=isStereo?[['left',0,'L'],['right',sensorW,'R']]:rightOnly?[['right',0,'R']]:[['left',0,'L']];
  for(const [side,offsetX,tag] of eyes){
    const accList=side==='left'?counts.left:counts.right;
    const liveList=detect?.metrics?.[side]?.corner_counts;
    for(let index=0;index<4;index++){
      const isRightCol=index===1||index===3,isBottomRow=index>=2;
      const x0=isRightCol?offsetX+sensorW-bw:offsetX,y0=isBottomRow?sensorH-bh:0;
      const acc=accList[index],done=acc>=spec.target_corners,activeHit=(liveList?.[index]||0)>0;
      ctx.fillStyle=done?'rgba(95,192,138,0.12)':activeHit?'rgba(224,168,74,0.24)':'rgba(224,168,74,0.08)';
      ctx.fillRect(x0,y0,bw,bh);
      ctx.strokeStyle=done?okColor:warnColor;ctx.lineWidth=activeHit&&!done?2.5:1.5;
      ctx.strokeRect(x0+0.75,y0+0.75,bw-1.5,bh-1.5);
      const label=`${CALIBRATION_CORNER_LABELS[index]} ${acc}/${spec.target_corners}`;
      const textW=ctx.measureText(label).width+8,labelX=isRightCol?x0+bw-textW-4:x0+4,labelY=isBottomRow?y0+bh-20:y0+4;
      ctx.fillStyle='rgba(12,14,18,0.82)';ctx.fillRect(labelX,labelY,textW,16);
      ctx.fillStyle=done?okColor:warnColor;ctx.fillText(label,labelX+4,labelY+12);
    }
    if(isStereo){
      ctx.fillStyle='rgba(12,14,18,0.82)';ctx.fillRect(offsetX+sensorW/2-11,4,22,16);
      ctx.fillStyle='#e6e8eb';ctx.fillText(tag,offsetX+sensorW/2-4,16);
    }
  }
  if(!detect)return;
  const common=new Set(Array.isArray(detect.common_ids)?detect.common_ids:[]);
  const steady=calibrationMotionPx===null||calibrationMotionPx<=CALIBRATION_STEADY_MAX_PX;
  const good=detect.ready_to_capture===true&&steady;
  const cornerColor=detect.ready_to_capture?okColor:warnColor;
  for(const [side,offsetX] of eyes){
    const raw=side==='left'?detect.left_corners:detect.right_corners;
    if(!Array.isArray(raw)||!raw.length)continue;
    const pts=raw.map(entry=>[offsetX+entry[1],entry[2]]);
    if(pts.length>=3){
      const hull=calibrationConvexHull(pts);
      ctx.beginPath();hull.forEach((p,i)=>i?ctx.lineTo(p[0],p[1]):ctx.moveTo(p[0],p[1]));ctx.closePath();
      ctx.strokeStyle=good?'rgba(95,192,138,0.72)':'rgba(224,168,74,0.62)';ctx.lineWidth=1.5;ctx.stroke();
    }
    for(const entry of raw){
      const id=entry[0],cx=offsetX+entry[1],cy=entry[2],shared=common.has(id);
      ctx.strokeStyle=shared?cornerColor:monoColor;ctx.lineWidth=shared?1.8:1.2;
      ctx.beginPath();ctx.arc(cx,cy,shared?4:3,0,Math.PI*2);ctx.stroke();
      if(shared){
        ctx.beginPath();ctx.moveTo(cx-6,cy);ctx.lineTo(cx+6,cy);ctx.moveTo(cx,cy-6);ctx.lineTo(cx,cy+6);ctx.stroke();
      }
    }
  }
  const minReq=detect.minimum_shared_corners||12;
  const statusText=detect.ready_to_capture
    ?(!steady?`SHARED ${detect.common_corners}/${minReq} · MOVING ${calibrationMotionPx.toFixed(1)} PX`:calibrationAutoCapture&&calibrationHoldFraction>0?`SHARED ${detect.common_corners}/${minReq} · HOLD ${Math.round(calibrationHoldFraction*100)}%`:`SHARED ${detect.common_corners}/${minReq} · READY`)
    :(detect.duplicate?`SHARED ${detect.common_corners}/${minReq} · DUPLICATE POSE`:`SHARED ${detect.common_corners}/${minReq} · NEED ${minReq}`);
  // Place in the open bottom centre of the primary eye (between BL and BR boxes).
  const tw=ctx.measureText(statusText).width+16,tx=Math.max(4,sensorW/2-tw/2);
  ctx.fillStyle='rgba(12,14,18,0.84)';ctx.fillRect(tx,height-24,tw,18);
  ctx.fillStyle=good?okColor:warnColor;ctx.fillText(statusText,tx+8,height-11);
}

function renderCalibration(status){
  calibrationSession=status;
  $('calibrationWorkspace').hidden=false;
  $('calibrationTargetGuide').hidden=true;
  if(status.target){
    const t=status.target,pairs=status.thresholds?.minimum_pairs||status.required_pairs||$('calibrationMinimumPairs').value;
    $('calibrationBoardSummary').textContent=`Board ${t.squares_x} × ${t.squares_y} · square ${(t.square_m*1000).toFixed(1).replace(/\.0$/,'')} mm · marker ${(t.marker_m*1000).toFixed(1).replace(/\.0$/,'')} mm · ${t.dictionary} · ${pairs} pairs`;
  }
  const minCov=calibrationThreshold(status,'minimum_coverage','calibrationMinimumCoverage');
  $('calibrationAccepted').textContent=`${status.accepted_pairs} / ${status.required_pairs}`;
  $('calibrationRejected').textContent=String(status.rejected_pairs);
  $('calibrationCoverage').textContent=`${Math.round(100*(status.coverage?.score||0))}%`;
  const corners=calibrationCornerCounts(status);
  $('calibrationOuterCorners').textContent=`${corners.met} / 8`;
  $('calibrationOuterCorners').className=corners.met===8?'state-ok':'';
  const maxL=status.coverage?.max_radius_left,maxR=status.coverage?.max_radius_right;
  $('calibrationMaxRadius').textContent=Number.isFinite(maxL)&&Number.isFinite(maxR)&&(maxL>0||maxR>0)?`${Math.round(maxL*100)}% │ ${Math.round(maxR*100)}%`:'—';
  const bandCounts=status.coverage?.size_band_counts;
  $('calibrationBands').textContent=bandCounts?`near ${bandCounts.near||0} · mid ${bandCounts.mid||0} · far ${bandCounts.far||0}`:(status.coverage?.size_bands?.join(' · ')||'—');
  for(const [side,list] of [['left',corners.left],['right',corners.right]]){
    list.forEach((count,index)=>{
      const cell=document.querySelector(`[data-corner-cell="${side}-${index}"]`);if(!cell)return;
      cell.textContent=`${count}/${corners.target}`;cell.className=count>=corners.target?'corner-ok':'corner-pending';
    });
  }
  const hint=calibrationNextPoseHint(status,minCov);
  $('calibrationNextHint').textContent=hint.text;$('calibrationNextHint').classList.toggle('ready',hint.ready);
  $('calibrationGuidance').textContent=status.message||'Continue collecting varied target poses.';
  const solveError=$('calibrationSolveError');
  if(status.last_error?.message){
    solveError.hidden=false;
    solveError.textContent=`${status.last_error.operation==='solve'?'Solve failed: ':status.last_error.operation==='capture'?'Capture failed: ':''}${status.last_error.message}`;
  }else{solveError.hidden=true;solveError.textContent='';}
  const newest=status.capture_summaries?.at(-1)||status.captures?.at(-1);
  $('calibrationCaptureState').textContent=newest?`Last pair: ${newest.accepted?'accepted':'retake'} · ${newest.common_corners} shared corners${!newest.accepted&&newest.reasons?.length?' · '+newest.reasons[0]:''}`:'';
  const occupied=calibrationCoverageCells(status);
  const counts=Array.isArray(status.coverage?.cell_counts)&&status.coverage.cell_counts.length===9
    ?status.coverage.cell_counts.map(v=>Math.max(0,Math.trunc(Number(v)||0)))
    :new Array(9).fill(0);
  if(!Array.isArray(status.coverage?.cell_counts)){
    for(const item of status.captures||[]){const metric=item.accepted&&item.quality?.left;if(metric&&Number.isFinite(metric.center_x)&&Number.isFinite(metric.center_y))counts[Math.min(2,Math.max(0,Math.floor(metric.center_y*3)))*3+Math.min(2,Math.max(0,Math.floor(metric.center_x*3)))]++;}
  }
  [...$('calibrationCoverageGrid').children].forEach((cell,index)=>{cell.classList.toggle('covered',occupied.has(index));cell.style.setProperty('--n',String(Math.min(6,counts[index]||(occupied.has(index)?1:0))));cell.textContent=counts[index]?String(counts[index]):'';});
  renderCaptureLog(status);
  const activeStep=calibrationStep(status.state);
  document.querySelectorAll('[data-calibration-step]').forEach(step=>step.classList.toggle('active',step.dataset.calibrationStep===activeStep));
  $('calibrationSolve').disabled=!calibrationCanSolve(status,minCov);
  $('calibrationCapture').disabled=calibrationCaptureBusy||status.state==='solving'||status.state==='activating'||status.state==='active';
  setCalibrationAutoCapture(calibrationAutoCapture);
  const hasCaptures=(status.capture_history_total||0)>0||(status.captures?.length||0)>0;
  $('calibrationPair').hidden=!hasCaptures;
  if(hasCaptures){
    const version=Date.now();
    $('calibrationLeftPreview').src=`/api/v1/calibration/preview/left?session=${status.session_id}&v=${version}`;
    $('calibrationRightPreview').src=`/api/v1/calibration/preview/right?session=${status.session_id}&v=${version}`;
  }
  if(status.validation){
    const result=status.validation,passed=result.status==='pass';
    $('calibrationResults').hidden=false;
    $('calibrationResultTitle').textContent=passed?'Calibration passed':'Calibration needs another capture set';
    $('calibrationResultBadge').textContent=passed?'Pass':'Retake';
    $('calibrationResultBadge').className=`state state-${passed?'ok':'bad'}`;
    $('calibrationRms').textContent=`${result.left_rms_px.toFixed(3)} / ${result.right_rms_px.toFixed(3)} px`;
    $('calibrationStereoRms').textContent=`${result.stereo_rms_px.toFixed(3)} px`;
    $('calibrationEpipolar').textContent=`${result.rectified_vertical_error_p95_px.toFixed(3)} px`;
    $('calibrationEpipolarMax').textContent=result.rectified_vertical_error_max_px.toFixed(3);
    $('calibrationSolvedBaseline').textContent=`${(1000*result.baseline_m).toFixed(2)} mm`;
    $('calibrationBaselineError').textContent=`${(1000*result.baseline_absolute_error_m).toFixed(2)} mm from measured`;
    $('calibrationViews').textContent=`${result.training_pairs} train · ${result.holdout_pairs} holdout`;
    $('calibrationOutliers').textContent=`${result.outlier_capture_ids.length} robust outlier${result.outlier_capture_ids.length===1?'':'s'}`;
    $('calibrationAccuracyNote').textContent=result.accuracy_note;
    renderCalibrationLimits(status,result);
    $('calibrationActivate').disabled=!passed||status.state==='active';
  }else{$('calibrationResults').hidden=true;}
  if(status.state==='active')$('calibrationActivationState').textContent=`Active preset ${status.bundle_id?.slice(0,16)}…`;
  updateCalibrationSourceHint();
  updateCalibrationHoldUi();
  drawCalibrationOverlay();
  syncCalibrationDetect();
}

function renderCaptureLog(status){
  const items=Array.isArray(status.capture_summaries)?status.capture_summaries:(status.captures||[]);
  const body=$('calibrationCaptureLog');body.replaceChildren();
  if(!items.length){const row=document.createElement('tr'),cell=document.createElement('td');cell.colSpan=4;cell.textContent='No captures yet';row.append(cell);body.append(row);return;}
  items.slice(-40).reverse().forEach((item,offset)=>{
    const row=document.createElement('tr'),metric=item.quality?.left;
    const cx=item.center_x??metric?.center_x,cy=item.center_y??metric?.center_y;
    const maxL=item.max_radius_left??metric?.max_radius_fraction,maxR=item.max_radius_right??item.quality?.right?.max_radius_fraction;
    const detail=!item.accepted&&item.reasons?.length?item.reasons[0]
      :Number.isFinite(cx)&&Number.isFinite(cy)?`${Math.round(100*cx)}%, ${Math.round(100*cy)}%${Number.isFinite(maxL)&&maxL>0?` · R ${Math.round(maxL*100)}%/${Math.round((maxR||0)*100)}%`:''}`:'—';
    const values=[String(item.index??(items.length-offset)),item.accepted?'Accepted':'Retake',item.common_corners??'—',detail];
    values.forEach((text,index)=>{const cell=document.createElement('td');cell.textContent=String(text);if(index===1)cell.className=item.accepted?'state-ok':'state-warn';row.append(cell);});
    body.append(row);
  });
}
function calibrationThreshold(status,key,inputId,scale=1){
  const value=Number(status.thresholds?.[key]);
  return Number.isFinite(value)?value*scale:Number($(inputId).value);
}
function renderCalibrationLimits(status,result){
  const rms=calibrationThreshold(status,'maximum_rms_px','calibrationMaximumRms'),epipolar=calibrationThreshold(status,'maximum_epipolar_p95_px','calibrationMaximumEpipolar');
  const tolerance=calibrationThreshold(status,'baseline_tolerance_m','calibrationBaselineTolerance',1000);
  const verdict=(id,pass)=>{$(id).textContent=pass===null?'—':pass?'Pass':'Fail';$(id).className=pass===null?'':pass?'state-ok':'state-bad';};
  const finite=value=>typeof value==='number'&&Number.isFinite(value);
  $('calibrationRmsLimit').textContent=`≤ ${rms} px`;verdict('calibrationRmsResult',finite(result.left_rms_px)&&finite(result.right_rms_px)?Math.max(result.left_rms_px,result.right_rms_px)<=rms:null);
  $('calibrationStereoRmsLimit').textContent=`≤ ${rms} px`;verdict('calibrationStereoRmsResult',finite(result.stereo_rms_px)?result.stereo_rms_px<=rms:null);
  $('calibrationEpipolarLimit').textContent=`≤ ${epipolar} px`;verdict('calibrationEpipolarResult',finite(result.rectified_vertical_error_p95_px)?result.rectified_vertical_error_p95_px<=epipolar:null);
  $('calibrationBaselineLimit').textContent=`± ${tolerance} mm`;verdict('calibrationBaselineResult',finite(result.baseline_absolute_error_m)?1000*result.baseline_absolute_error_m<=tolerance:null);
  const audit=result.lens_domain_audit;
  if(audit?.left&&audit?.right){
    const ok=audit.left.passed===true&&audit.right.passed===true;
    $('calibrationLensDomain').textContent=result.distortion_model?`${result.distortion_model} · L/R`:'Left / right';
    verdict('calibrationLensDomainResult',ok);
  }else{$('calibrationLensDomain').textContent='—';verdict('calibrationLensDomainResult',null);}
}
function renderBoardSummary(){
  $('calibrationBoardSummary').textContent=`Board ${$('charucoSquaresX').value} × ${$('charucoSquaresY').value} · square ${$('charucoSquareMm').value} mm · marker ${$('charucoMarkerMm').value} mm · ${$('charucoDictionary').value} · baseline ${$('calibrationBaseline').value} mm · ${$('calibrationMinimumPairs').value} pairs`;
}
$('calibrationSetupForm').addEventListener('input',renderBoardSummary);
renderBoardSummary();

$('calibrationSetupForm').addEventListener('submit',async event=>{
  event.preventDefault();$('calibrationSetupError').textContent='';$('calibrationSetupState').textContent='Creating session…';
  try{
    const status=await calibrationOperation('/api/v1/calibration/session',calibrationConfiguration());
    localStorage.setItem(CALIBRATION_SESSION_KEY,status.session_id);
    calibrationDetectUnsupported=false;calibrationDetect=null;calibrationPrevDetect=null;calibrationDetectAt=0;
    $('calibrationActivationState').textContent='';$('calibrationError').textContent='';
    calibrationAutoCapture=true;renderCalibration(status);
    $('calibrationSetupState').textContent='Session created · raw synchronized capture is ready';
  }catch(error){$('calibrationSetupState').textContent='';$('calibrationSetupError').textContent=error.message;}
});

async function applyCalibrationPreview(){
  if(!encoding)await refreshEncoding();
  if(!encoding)throw new Error('Streaming configuration is unavailable');
  if(encodingFormDirty)throw new Error('Apply or discard pending Preview encoder changes in System first.');
  if(!calibrationOriginalSource){calibrationOriginalSource=encoding.source;$('calibrationRestorePreview').disabled=false;}
  const source=$('calibrationPreviewSide').value;
  const requested={...encoding,schema_version:1,source};
  encoding=await (await api('/api/v1/encoding',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(requested)})).json();
  encodingFormDirty=false;showEncodingConfig(encoding);
  restartStreams();
}

$('calibrationEnablePreview').onclick=async()=>{
  $('calibrationError').textContent='';$('calibrationEnablePreview').disabled=true;$('calibrationEnablePreview').textContent='Applying shared source…';
  try{await applyCalibrationPreview();$('calibrationEnablePreview').textContent='Shared positioning source saved';}
  catch(error){$('calibrationError').textContent=error.message;$('calibrationEnablePreview').textContent='Apply shared positioning source';}
  finally{$('calibrationEnablePreview').disabled=false;}
};
$('calibrationRestorePreview').onclick=async()=>{
  if(!calibrationOriginalSource)return;
  try{
    encoding=await (await api('/api/v1/encoding',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({...encoding,source:calibrationOriginalSource})})).json();
    calibrationOriginalSource=null;$('calibrationRestorePreview').disabled=true;$('calibrationEnablePreview').textContent='Apply shared positioning source';
    showEncodingConfig(encoding);restartStreams();
  }catch(error){$('calibrationError').textContent=error.message;}
};
$('calibrationAutoToggle').onclick=()=>setCalibrationAutoCapture(!calibrationAutoCapture);

async function runCalibrationCapture(trigger='manual'){
  if(!calibrationSession||calibrationCaptureBusy)return;
  calibrationCaptureBusy=true;stopCalibrationDetect();
  $('calibrationError').textContent='';$('calibrationCapture').disabled=true;
  $('calibrationCaptureState').textContent=trigger==='auto'?'Auto-capturing synchronized raw ISP pair…':'Capturing both raw ISP frames and checking target quality…';
  updateCalibrationHoldUi();
  try{
    const status=await calibrationOperation('/api/v1/calibration/capture',{session_id:calibrationSession.session_id});
    const newest=status.capture_summaries?.at(-1)||status.captures?.at(-1);
    if(newest)playCalibrationChime(Boolean(newest.accepted));
    calibrationCooldownUntil=Date.now()+CALIBRATION_COOLDOWN_MS;
    const minCov=calibrationThreshold(status,'minimum_coverage','calibrationMinimumCoverage');
    const wasAuto=calibrationAutoCapture;
    if(wasAuto&&calibrationTargetsMet(status,minCov))calibrationAutoCapture=false;
    calibrationCaptureBusy=false;
    renderCalibration(status);
    if(wasAuto&&!calibrationAutoCapture)$('calibrationCaptureState').textContent='All targets met · auto-capture paused · ready to solve';
  }catch(error){
    calibrationCaptureBusy=false;calibrationCooldownUntil=Date.now()+CALIBRATION_COOLDOWN_MS;
    $('calibrationError').textContent=error.message;
    if(calibrationAutoCapture)setCalibrationAutoCapture(false);
    $('calibrationCapture').disabled=!calibrationSession||calibrationSession.state==='solving'||calibrationSession.state==='active';
    syncCalibrationDetect();
  }
}
$('calibrationCapture').onclick=()=>runCalibrationCapture('manual');
document.addEventListener('keydown',event=>{
  if(event.code!=='Space'||event.repeat||selectedPage!=='calibrate'||!calibrationSession||$('calibrationCapture').disabled)return;
  const tag=document.activeElement?.tagName;
  if(['INPUT','SELECT','TEXTAREA','BUTTON','A','SUMMARY'].includes(tag))return;
  event.preventDefault();runCalibrationCapture('manual');
});

async function refreshCalibrationSession(){
  if(!calibrationSession?.session_id)return;
  try{
    const envelope=await (await api(`/api/v1/calibration?session=${encodeURIComponent(calibrationSession.session_id)}`)).json();
    if(envelope.status==='ok'&&envelope.result)renderCalibration(envelope.result);
  }catch(_){}
}
$('calibrationSolve').onclick=async()=>{
  if(!calibrationSession||calibrationCaptureBusy)return;
  calibrationCaptureBusy=true;stopCalibrationDetect();
  $('calibrationError').textContent='';$('calibrationSolveError').hidden=true;$('calibrationSolveError').textContent='';
  $('calibrationSolve').disabled=true;$('calibrationCapture').disabled=true;
  $('calibrationCaptureState').textContent='Solving robust intrinsics and stereo geometry; this can take a minute…';
  try{
    const status=await calibrationOperation('/api/v1/calibration/solve',{session_id:calibrationSession.session_id});
    calibrationCaptureBusy=false;renderCalibration(status);
  }catch(error){
    calibrationCaptureBusy=false;$('calibrationCaptureState').textContent='';
    $('calibrationSolveError').hidden=false;$('calibrationSolveError').textContent=`Solve failed: ${error.message}`;
    await refreshCalibrationSession();
    const minCov=calibrationThreshold(calibrationSession,'minimum_coverage','calibrationMinimumCoverage');
    $('calibrationSolve').disabled=!calibrationCanSolve(calibrationSession,minCov);
    $('calibrationCapture').disabled=!calibrationSession||calibrationSession.state==='solving'||calibrationSession.state==='active';
    syncCalibrationDetect();
  }
};
$('calibrationActivate').onclick=async()=>{
  if(!calibrationSession)return;
  $('calibrationActivationState').textContent='Activating immutable preset and restarting depth processing…';
  try{renderCalibration(await calibrationOperation('/api/v1/calibration/activate',{session_id:calibrationSession.session_id}));setTimeout(refreshHealth,2000);}
  catch(error){$('calibrationActivationState').textContent=error.message;}
};
$('calibrationRollback').onclick=async()=>{
  $('calibrationActivationState').textContent='Rolling back and restarting depth processing…';
  try{const result=await calibrationOperation('/api/v1/calibration/rollback',{});$('calibrationActivationState').textContent=result.active_bundle_id?`Restored ${result.active_bundle_id.slice(0,16)}…`:'Restored the previous calibration and capture policy';setTimeout(()=>{refreshHealth();refreshSetupStatus();},2000);}
  catch(error){$('calibrationActivationState').textContent=error.message;}
};

async function restoreCalibrationSession(){
  const sessionId=localStorage.getItem(CALIBRATION_SESSION_KEY);
  if(!sessionId)return;
  try{
    const envelope=await (await api(`/api/v1/calibration?session=${encodeURIComponent(sessionId)}`)).json();
    if(envelope.status==='ok'&&envelope.result)renderCalibration(envelope.result);
  }catch(_){localStorage.removeItem(CALIBRATION_SESSION_KEY);}
}

async function refreshDiagnostics(){
  $('downloadDiagnostics').disabled=true;
  try{
    const payload=await(await api('/api/v1/diagnostics')).json();
    if(payload.result?.schema_version!==1||payload.result?.report_type!=='nuvo-depth-support')throw new Error('Unavailable report');
    supportReport=payload.result;
    $('diagnosticJson').textContent=JSON.stringify(supportReport,null,2);
    $('installedVersions').textContent=Object.entries(supportReport.versions||{}).map(([name,version])=>`${name}: ${version}`).join('\n')||'Installed versions unavailable; inspect dpkg-query.';
    renderDeviceVersion();
    $('upgradeNotice').textContent=supportReport.upgrade?.notice||'Release availability has not been checked.';
    $('upgradeCommand').textContent=supportReport.upgrade?.command||'Approved installation reference is unavailable; inspect the release guide.';
    $('downloadDiagnostics').disabled=false;
  }catch(_){
    supportReport=null;
    $('diagnosticJson').textContent='Diagnostics unavailable. Reconnect, or run sudo nuvoctl diagnostics --json in the Pi terminal.';
    $('installedVersions').textContent='Installed versions unavailable.';
    $('upgradeCommand').textContent='Read the approved release guide; no verified command was obtained.';
  }
}
$('refreshDiagnostics').addEventListener('click',refreshDiagnostics);
function renderDeviceVersion(){
  const versions=Object.entries(supportReport?.versions||{});
  const primary=versions.find(([name])=>/^nuvo-depth$/.test(name))||versions.find(([name])=>/nuvo/.test(name))||versions[0];
  $('deviceVersion').textContent=primary?String(primary[1]):'—';$('deviceVersion').title=primary?`${primary[0]} ${primary[1]}`:'';
}
$('downloadDiagnostics').addEventListener('click',()=>{
  if(!supportReport)return;
  const url=URL.createObjectURL(new Blob([JSON.stringify(supportReport,null,2)+'\n'],{type:'application/json'}));
  const link=document.createElement('a');link.href=url;link.download='nuvo-depth-support.json';link.click();
  setTimeout(()=>URL.revokeObjectURL(url),1000);
});
$('copyDiagnostics').addEventListener('click',async()=>{
  if(!supportReport)await refreshDiagnostics();
  if(!supportReport)return;
  try{await navigator.clipboard.writeText($('diagnosticJson').textContent);$('copyDiagnosticsState').textContent='Copied';}
  catch(error){$('copyDiagnosticsState').textContent=`Copy unavailable: ${error.message}`;}
});

async function restoreSession() {
  try {
    await connectSession();
    await refreshSetupStatus();
    await Promise.all([refreshHealth(),refreshTransport(),refreshEncoding(),refreshStereo(),refreshExposure(),refreshCapabilities()]);
    if(lastHealth){
      if(!$('calibrationWidth').value)$('calibrationWidth').value=lastHealth.image_width||728;
      if(!$('calibrationHeight').value)$('calibrationHeight').value=lastHealth.image_height||544;
      $('calibrationRates').value=String(lastHealth.capture_target_hz||$('calibrationRates').value||60);
    }
    await restoreCalibrationSession();restartStreams();
    if(!supportReport)refreshDiagnostics();
  } catch (error) {
    setConnectionState('Offline','bad');
    $('diagnosticJson').textContent=error.message;
  }
}

// Performance sample model. Retain observations, never synthesize frame history.
function timingValue(value){return typeof value==='number'&&Number.isFinite(value)&&value>=0?value:null;}
function depthPublicationCount(health){return timingValue(health.matched_frames)??timingValue(health.published_frames);}
function recordPerformanceSample(model,health,now){
  const published=depthPublicationCount(health),run=health.run_uuid||'';
  if(model.run!==run||(published!==null&&model.published!==null&&published<model.published)||model.samples.at(-1)?.time>now){model.samples=[];model.published=null;model.sampledPublished=null;model.run=run;}
  const measured=health.matcher_statistics&&timingValue(health.matched_frames)!==null
    ?(published>0?{...health,...health.matcher_statistics}:{...health,processing_ms:null}):health;
  model.stale=false;model.latest=measured;
  model.samples=model.samples.filter(sample=>sample.time>=now-60000);
  const value=timingValue(measured.processing_ms);
  if(published!==null&&published>0&&published!==model.sampledPublished&&value!==null){model.samples.push({time:now,value});model.samples=model.samples.slice(-120);model.sampledPublished=published;}
  model.published=published;
}
function sampledP95(samples){if(!samples.length)return null;const values=samples.map(s=>s.value).sort((a,b)=>a-b);return values[Math.ceil(values.length*.95)-1];}
function performanceStages(health){
  const total=timingValue(health?.processing_ms);
  const stages=[['Rectification',health?.rectification_ms],['Stereo preparation',health?.stereo_preprocess_ms],['Stereo match',health?.stereo_match_ms],['Disparity filtering',health?.stereo_postprocess_ms]].map(([name,value])=>({name,value:timingValue(value)}));
  const accounted=stages.reduce((sum,s)=>sum+(s.value??0),0);
  stages.push({name:'Depth + overhead',value:total!==null&&stages.every(s=>s.value!==null)&&accounted<=total+.05?Math.max(0,total-accounted):null});
  return stages.map(s=>({...s,share:total>0&&s.value!==null?100*s.value/total:null})).sort((a,b)=>(b.value??-1)-(a.value??-1));
}

// The Monitor signal strip owns the only performance component.
function placePerformanceMonitor(page){
  $('performanceMonitor').hidden=page!=='monitor';
  if(!$('performanceMonitor').hidden)renderPerformanceMonitor();
}
// Signal history: one sample per successful health poll over a 60 s window.
// soc_temperature_c, throttle_flags and cpu_frequency_mhz are optional
// provisions; absent fields stay null and render as "not reported".
function recordSignalSample(model,health,depthRate,now){
  const run=health.run_uuid||'';
  if(model.run!==run||model.samples.at(-1)?.time>now){model.samples=[];model.run=run;}
  const number=value=>typeof value==='number'&&Number.isFinite(value)?value:null;
  const previous=model.samples.at(-1);
  const gapsLeft=number(health.left_sensor_sequence_gaps),gapsRight=number(health.right_sensor_sequence_gaps),skips=number(health.publication_sequence_gaps);
  const comparable=previous&&gapsLeft!==null&&gapsRight!==null&&previous.gapsLeft!==null&&previous.gapsRight!==null;
  model.samples.push({time:now,depthRate:number(depthRate),
    exposureLeft:number(health.left_reported_exposure_us),exposureRight:number(health.right_reported_exposure_us),
    gapsLeft,gapsRight,newGaps:comparable?Math.max(0,gapsLeft-previous.gapsLeft)+Math.max(0,gapsRight-previous.gapsRight):null,
    skips,newSkips:skips!==null&&previous?.skips!=null?Math.max(0,skips-previous.skips):null,temperature:number(health.soc_temperature_c),
    throttle:Number.isSafeInteger(health.throttle_flags)?health.throttle_flags:null,frequency:number(health.cpu_frequency_mhz)});
  model.samples=model.samples.filter(sample=>sample.time>=now-60000).slice(-120);
}
function renderPerformanceMonitor(){
  const monitor=$('performanceMonitor');if(monitor.hidden)return;
  performanceModel.samples=performanceModel.samples.filter(s=>s.time>=Date.now()-60000);
  const latest=performanceModel.latest,total=timingValue(latest?.processing_ms),budget=1000/analysisTarget,delta=total===null?null:total-budget;
  setMeasurement('performanceLatest',total===null?null:total.toFixed(1),'ms');
  const p95=sampledP95(performanceModel.samples);setMeasurement('performanceP95',p95===null?null:p95.toFixed(1),'ms');
  setMeasurement('performanceDelta',delta===null?null:Math.abs(delta).toFixed(1),'ms');
  $('performanceDeltaLabel').textContent=delta===null?'Budget difference':delta>0?'Over budget':'Headroom';
  const status=$('performanceBudgetStatus');status.className='state'+(delta===null?'':delta>0?' state-warn':' state-ok');
  status.textContent=performanceModel.stale?(performanceModel.samples.length?'Disconnected · last known history':'Disconnected'):total===null?'Waiting for samples':delta>0?`Compute over budget · ${(total/budget).toFixed(1)}×`:'Compute within budget';
  $('performanceBudgetNote').textContent=`${budget.toFixed(budget%1?1:0)} ms compute budget · ${analysisTarget} fps analysis target`;
  renderStageBar(latest);
  renderSignalValues();
  drawSignals();
}
function renderStageBar(latest){
  const bar=$('performanceStages');bar.replaceChildren();
  const stages=latest?performanceStages(latest):[];
  const measured=stages.filter(stage=>stage.value!==null&&stage.share!==null&&stage.share>0);
  if(!measured.length){$('performanceBottleneck').textContent='Waiting for stage timings';bar.setAttribute('aria-label','Stage timings unavailable');return;}
  for(const stage of measured){
    const segment=document.createElement('span');segment.style.flex=`${stage.share} 1 0`;
    segment.title=`${stage.name} · ${stage.value.toFixed(1)} ms · ${stage.share.toFixed(0)}%`;
    segment.textContent=stage.share>=12?`${STAGE_SHORT[stage.name]||stage.name} ${stage.value.toFixed(0)}`:'';bar.append(segment);
  }
  bar.setAttribute('aria-label',measured.map(stage=>`${stage.name} ${stage.value.toFixed(1)} ms`).join(', '));
  $('performanceBottleneck').textContent=`${stages[0].name} is the largest cost · ${stages[0].value.toFixed(1)} ms, ${stages[0].share.toFixed(0)}%`;
}
function renderSignalValues(){
  const samples=signalModel.samples,last=samples.at(-1);
  if(last&&last.exposureLeft!==null&&last.exposureRight!==null){
    const value=$('exposureSignal'),unit=document.createElement('span');unit.className='metric-unit';unit.textContent=' µs';
    value.textContent=`${last.exposureLeft.toFixed(0)} │ ${last.exposureRight.toFixed(0)}`;value.append(unit);
  }
  else $('exposureSignal').textContent='—';
  if(last&&last.gapsLeft!==null){
    const added=samples.reduce((sum,sample)=>sum+(sample.newGaps??0),0);
    $('gapSensor').textContent=`${last.gapsLeft} │ ${last.gapsRight}`;$('gapSensor').title=`${added} new in the last 60 s`;
    $('gapSensor').classList.toggle('state-warn',added>0);
  } else $('gapSensor').textContent='—';
  // The device reports a lifetime counter; show the rate over the visible window.
  const skipSamples=samples.filter(sample=>sample.newSkips!==null),skipSpan=skipSamples.length?(last.time-samples.find(sample=>sample.skips!==null).time)/1000:0;
  if(skipSamples.length&&skipSpan>0)setMeasurement('gapPublication',(skipSamples.reduce((sum,sample)=>sum+sample.newSkips,0)/skipSpan).toFixed(1),'/s');
  else $('gapPublication').textContent=last?.skips==null?'—':'measuring';
  $('gapPublication').title=last?.skips==null?'':`${last.skips} since the service started · intentional demand and cadence skips, not lost frames`;
  const hasSoc=samples.some(sample=>sample.temperature!==null||sample.throttle!==null||sample.frequency!==null);
  $('socSignalRow').hidden=!hasSoc;
  if(hasSoc){
    const temperatures=samples.filter(sample=>sample.temperature!==null);
    $('thermalEmpty').hidden=temperatures.length>0;
    const tempEl=$('thermalValue');
    if(last?.temperature!=null){
      setMeasurement('thermalValue',last.temperature.toFixed(1),'°C');
      if(last.frequency!=null){const freq=document.createElement('span');freq.className='metric-unit';freq.textContent=` · ${Math.round(last.frequency)} MHz`;tempEl.append(freq);}
    } else if(last?.frequency!=null){
      setMeasurement('thermalValue',Math.round(last.frequency),'MHz');
    } else tempEl.textContent='—';
    tempEl.title=last?.frequency==null?'':`ARM core ${last.frequency.toFixed(0)} MHz`;
    const throttle=last?.throttle==null?null:window.NuvoDeviceSettings.throttleState(last.throttle);
    $('throttleValue').textContent=throttle?throttle.label:'—';
    $('throttleValue').className=throttle?.now.length?'state-bad':throttle?.sinceBoot.length?'state-warn':'';
  }
}
function formatAxis(value){return Number.isInteger(value)?String(value):value>=10?value.toFixed(0):value.toFixed(1);}
function drawTrace(svg,lines,{min=0,max=null,budget=null,bars=null,unit=''}={}){
  const width=svg.parentElement.clientWidth;if(width<60)return;
  // Without a budget line the scale maximum is labelled top-left; keep the
  // plot below that label so traces never run through it.
  const height=42,top=budget===null?13:4,bottom=4,now=Date.now(),x=time=>(time-(now-60000))/60000*width;
  const values=lines.flatMap(line=>line.points.map(point=>point.value)).filter(value=>value!==null);
  if(budget!==null)values.push(budget);if(bars)values.push(...bars.map(bar=>bar.value).filter(value=>value!==null));
  const upper=max??Math.max(min+1,...values)*1.15,y=value=>top+(height-top-bottom)*(1-(value-min)/(upper-min||1));
  const add=(tag,attrs,text)=>{const element=document.createElementNS(SVG_NS,tag);Object.entries(attrs).forEach(([key,value])=>element.setAttribute(key,String(value)));if(text!==undefined)element.textContent=text;svg.append(element);return element;};
  svg.replaceChildren();svg.setAttribute('viewBox',`0 0 ${width} ${height}`);
  add('line',{x1:0,x2:width,y1:height-bottom,y2:height-bottom,class:'trace-grid'});
  // Label the budget line when there is one; otherwise label the scale maximum.
  if(budget!==null){const level=y(budget);add('line',{x1:0,x2:width,y1:level,y2:level,class:'trace-budget'});add('text',{x:width-2,y:level<13?level+10:level-3,'text-anchor':'end',class:'trace-axis'},`${formatAxis(budget)} ${unit}`.trim());}
  else add('text',{x:2,y:9,class:'trace-axis'},`${formatAxis(upper)} ${unit}`.trim());
  for(const bar of bars||[])if(bar.value>0){const h=Math.max(2,(height-top-bottom)*bar.value/upper);add('rect',{x:x(bar.time)-1.5,y:height-bottom-h,width:3,height:h,class:'trace-bar'});}
  for(const line of lines){
    const points=line.points.filter(point=>point.value!==null&&point.time>=now-60000);
    if(points.length>1)add('path',{d:points.map((point,index)=>`${index?'L':'M'}${x(point.time).toFixed(1)} ${y(point.value).toFixed(1)}`).join(' '),class:`trace-line${line.secondary?' secondary':''}`});
    else if(points.length===1)add('circle',{cx:x(points[0].time),cy:y(points[0].value),r:2,class:'trace-line'});
  }
  svg.cursor=add('line',{x1:-10,x2:-10,y1:0,y2:height,class:'trace-cursor',visibility:'hidden'});
}
function drawSignals(){
  if($('performanceMonitor').hidden)return;
  const samples=signalModel.samples,series=key=>samples.map(sample=>({time:sample.time,value:sample[key]}));
  drawTrace($('performanceChart'),[{points:performanceModel.samples}],{budget:1000/analysisTarget,unit:'ms'});
  $('performanceEmpty').hidden=performanceModel.samples.length>0;
  drawTrace($('depthRateTrace'),[{points:series('depthRate')}],{budget:Number(lastHealth?.capture_target_hz)||null,unit:'fps'});
  drawTrace($('exposureTrace'),[{points:series('exposureLeft')},{points:series('exposureRight'),secondary:true}],{unit:'µs'});
  drawTrace($('gapTrace'),[],{bars:samples.map(sample=>({time:sample.time,value:sample.newGaps})),max:Math.max(4,...samples.map(sample=>sample.newGaps??0)),unit:'sensor gaps'});
  if(!$('socSignalRow').hidden)drawTrace($('thermalTrace'),[{points:series('temperature')}],{min:30,max:Math.max(90,...samples.map(sample=>sample.temperature??0)),unit:'°C'});
}
function nearest(samples,time){return samples.length?samples.reduce((a,b)=>Math.abs(a.time-time)<Math.abs(b.time-time)?a:b):null;}
function showSignalCursor(event){
  const trace=$('performanceChart').parentElement.getBoundingClientRect();
  if(trace.width<60)return;
  const fraction=(event.clientX-trace.left)/trace.width;
  if(fraction<0||fraction>1){hideSignalCursor();return;}
  const now=Date.now(),time=now-60000+fraction*60000;
  for(const svg of $('signalRows').querySelectorAll('svg'))if(svg.cursor){const x=fraction*svg.parentElement.clientWidth;svg.cursor.setAttribute('x1',x);svg.cursor.setAttribute('x2',x);svg.cursor.setAttribute('visibility','visible');}
  const compute=nearest(performanceModel.samples,time),signal=nearest(signalModel.samples,time),parts=[`−${((now-time)/1000).toFixed(0)} s`];
  if(compute&&Math.abs(compute.time-time)<4000)parts.push(`compute ${compute.value.toFixed(1)} ms`);
  if(signal&&Math.abs(signal.time-time)<4000){
    if(signal.depthRate!==null)parts.push(`depth ${signal.depthRate.toFixed(1)} fps`);
    if(signal.exposureLeft!==null)parts.push(`exposure ${signal.exposureLeft.toFixed(0)} │ ${signal.exposureRight?.toFixed(0)??'—'} µs`);
    if(signal.newGaps!==null)parts.push(`new sensor gaps ${signal.newGaps}`);
    if(signal.temperature!==null)parts.push(`SoC ${signal.temperature.toFixed(1)} °C${signal.frequency!==null?` · ${Math.round(signal.frequency)} MHz`:''}`);
    else if(signal.frequency!==null)parts.push(`SoC ${Math.round(signal.frequency)} MHz`);
  }
  const readout=$('performanceTooltip');readout.textContent=parts.join(' · ');readout.hidden=false;
}
function hideSignalCursor(){
  $('performanceTooltip').hidden=true;
  for(const svg of $('signalRows').querySelectorAll('svg'))svg.cursor?.setAttribute('visibility','hidden');
}
function updateAppliedSummaries(){
  document.querySelectorAll('[data-capture-summary]').forEach(e=>e.textContent=exposure?exposure.mode==='auto'?'Auto exposure':`${Number(exposure.manual_exposure_us).toLocaleString()} µs · ${exposure.manual_analogue_gain}×`:'Loading');
  document.querySelectorAll('[data-matcher-summary]').forEach(e=>e.textContent=stereo?stereo.algorithm==='census_sgm'?`CS-Census SGM · ${stereo.search_range} px · 9 × 7 window`:`${stereo.algorithm==='bm'?'StereoBM':'SGBM'} · ${stereo.search_range} px · ${stereo.block_size} px block`:'Loading');
}
function updateLiveMetrics(health){
  document.querySelectorAll('[data-live-metric]').forEach(e=>{const key=e.dataset.liveMetric;e.textContent=key==='capture'?`Capture target · ${health?.capture_target_hz??'—'} fps`:key==='depth'?`Depth output · ${depthOutputRate===null?'—':depthOutputRate.toFixed(1)} fps`:`Compute · ${health?.processing_ms==null?'—':Number(health.processing_ms).toFixed(1)} ms`;});
  document.querySelectorAll('[data-live-resolution]').forEach(e=>e.textContent=`${health?.depth_width??'—'} × ${health?.depth_height??'—'} depth grid`);
  document.querySelectorAll('[data-live-calibration]').forEach(e=>{e.classList.toggle('accepted',calibrationReadiness?.accepted===true);e.textContent=calibrationReadiness?.state==='preview_enabled'?'Provisional calibration · distance accuracy unverified':calibrationReadiness?.label||'Calibration status unavailable';e.title=calibrationReadiness?.message||'Refresh calibration readiness.';});
}

// Settings retain their edit base while device polling continues.
function fieldValue(control){return control.type==='checkbox'?control.checked:control.value;}
function setFormBaseline(id){
  const c=formControllers.get(id);if(!c)return;
  c.baseline=new Map(c.controls.map(input=>[input.id,fieldValue(input)]));c.loaded=true;c.attempted=false;c.errors=new Map();
  if(!c.busy){c.controls.forEach(input=>input.disabled=false);c.updateMode();}
  if(restoredDraftForms.has(id))window.NuvoDeviceSettings.clearDraft(window.NuvoDeviceSettings.DEFINITIONS[{algorithmForm:'algorithm',encodingForm:'encoding',exposureForm:'exposure'}[id]].path);
  if(!restoredDraftForms.has(id)){
    restoredDraftForms.add(id);const kind={algorithmForm:'algorithm',encodingForm:'encoding',exposureForm:'exposure'}[id],saved=window.NuvoDeviceSettings.loadDraft(kind);
    if(saved){for(const input of c.controls)if(Object.hasOwn(saved.fields,input.id)){if(input.type==='checkbox')input.checked=saved.fields[input.id];else input.value=saved.fields[input.id];}
      configurationRevisions.set(window.NuvoDeviceSettings.DEFINITIONS[kind].path,saved.revision);
      c.form.dispatchEvent(new Event('input',{bubbles:true}));c.updateMode();
    }
  }
  updateFormUi(c);
}
function setFormBusy(id,busy){
  const c=formControllers.get(id);if(!c)return;c.busy=busy;c.form.setAttribute('aria-busy',String(busy));
  if(busy)c.controls.forEach(input=>input.disabled=true);
  else {c.controls.forEach(input=>input.disabled=!c.loaded);if(c.loaded)c.updateMode();}
  updateFormUi(c);
}
function changedControls(c,root=c.form){return [...root.querySelectorAll('input:not([type="hidden"]),select')].filter(i=>c.baseline.has(i.id)&&c.baseline.get(i.id)!==fieldValue(i));}
function toneSaveStatus(status){
  const text=status.textContent;
  status.className=/rejected/.test(text)?'chip chip-red':/^Applied|commands reloaded|preview available/.test(text)?'chip chip-green':/^Saved|Applying/.test(text)?'chip chip-blue':/pending change|Device changed/.test(text)?'chip chip-amber':'';
}
function fieldError(control,message){
  const label=control.closest('label');let error=label.querySelector('.field-error');
  if(!error){error=document.createElement('p');error.className='field-error';error.id=control.id+'Error';error.setAttribute('role','alert');label.append(error);control.setAttribute('aria-describedby',((control.getAttribute('aria-describedby')||'')+' '+error.id).trim());}
  error.hidden=!message;error.textContent=message||'';if(message)control.setAttribute('aria-invalid','true');else control.removeAttribute('aria-invalid');
}
function validateSettings(c){
  const errors=new Map();c.controls.filter(i=>!i.disabled).forEach(i=>{if(!i.validity.valid)errors.set(i.id,i.validationMessage);});
  const number=id=>Number($(id).value),issue=(id,text)=>errors.set(id,text);
  if(c.form.id==='algorithmForm'){
    const algo=$('algorithmType').value,mode=$('sgbmMode').value,minD=number('minDisparity'),range=number('searchRange'),maxD=number('maxDisparity');
    const liveGrid=!lastHealth?.fixture&&lastHealth?.depth_width>=64&&lastHealth?.depth_height>=64;
    const matchingW=liveGrid?lastHealth.depth_width:728,matchingH=liveGrid?lastHealth.depth_height:544;
    const effectiveBlock=algo==='census_sgm'?9:number('blockSize');
    if(minD>=maxD)issue('maxDisparity','Maximum must be greater than minimum disparity.');
    else if(maxD>minD+range)issue('maxDisparity','Maximum must lie inside the search range.');
    if(minD+range>=matchingW)issue('searchRange','Search interval leaves no non-border image region.');
    else if(effectiveBlock>matchingH||minD+range>matchingW-effectiveBlock+1){
      issue('searchRange',algo==='census_sgm'
        ?`CS-Census SGM 9 × 7 window requires minimum disparity plus search range at most ${matchingW-8} px.`
        :`Block size ${effectiveBlock} px requires minimum disparity plus search range at most ${matchingW-effectiveBlock+1} px.`);
    }
    if(algo==='census_sgm'&&mode!=='3way')issue('sgbmMode','CS-Census SGM supports 3-way L2-resident paths only.');
    if(algo==='sgbm'&&mode==='hh'&&matchingW*matchingH*range>40000000)issue('searchRange','OpenCV SGBM HH mode exceeds the 40M-hypothesis Pi 5 memory budget.');
  }else if(c.form.id==='exposureForm'){
    if(number('autoMinMedian')>number('autoTargetMedian')||number('autoTargetMedian')>number('autoMaxMedian'))issue('autoTargetMedian','Target median must be inside the Auto deadband.');
    if(number('autoMinExposure')>number('autoMaxExposure'))issue('autoMaxExposure','Maximum must be at least the minimum exposure.');
    if(number('autoMinGain')>number('autoMaxGain'))issue('autoMaxGain','Maximum must be at least the minimum gain.');
  }else if(c.form.id==='encodingForm'){
    if(!$('streamEncoderEnabled').checked&&!$('streamRawEnabled').checked)issue('streamRawEnabled','Keep raw delivery or the monitoring encoder enabled.');
    if((number('streamWidth')===0)!==(number('streamHeight')===0))issue(number('streamWidth')===0?'streamWidth':'streamHeight','Set both dimensions, or leave both at 0 for native resolution.');
  }
  c.errors=errors;return !errors.size;
}
function updateFormUi(c,edited=false){
  if(c.attempted&&!c.busy)validateSettings(c);
  c.controls.forEach(i=>fieldError(i,c.errors.get(i.id)));
  const changed=changedControls(c).length;
  const status=$(c.status);const submit=c.form.querySelector('button[type="submit"]');if(submit)submit.disabled=!c.loaded||!changed||c.busy;$(c.reset).disabled=!c.loaded||!changed||c.busy;
  const changedIds=new Set(changedControls(c).map(input=>input.id));
  c.controls.forEach(input=>input.closest('label')?.classList.toggle('dirty',changedIds.has(input.id)));
  if(RAIL_FORMS.includes(c.form.id))updateApplyBar();
  if(changed&&!c.busy){status.textContent=changed+' pending '+(changed===1?'change':'changes');status.className='chip chip-amber';}
  else {status.className='';if(edited||!status.textContent||/pending change|Unsaved changes|Loading device settings/.test(status.textContent))status.textContent=c.loaded?(RAIL_FORMS.includes(c.form.id)?'':'No pending changes'):'Loading device settings…';}
  toneSaveStatus(status);
  c.form.querySelectorAll('.advanced-group').forEach(group=>{
    const own=[...group.querySelectorAll('input,select')],values=[];
    (group.dataset.summaryFields||'').split(',').filter(Boolean).forEach(item=>{const [id,label,unit]=item.split(':'),input=$(id);if(!input||input.disabled||input.closest('label').hidden)return;const value=input.tagName==='SELECT'?input.selectedOptions[0]?.textContent.split(' · ')[0]:input.value===''?'—':Number(input.value).toLocaleString(undefined,{maximumFractionDigits:4});values.push(`${label} ${value}${unit?' '+unit:''}`);});
    group.querySelector('.group-values').textContent=values.length?values.join(' · '):group.classList.contains('auto-advanced')?'Available in Auto exposure mode':'Available when enabled';
    const badges=group.querySelector('.group-badges');badges.replaceChildren();
    const chip=(text,tone)=>{const e=document.createElement('span');e.className='chip chip-'+tone;e.textContent=text;badges.append(e);};
    const count=changedControls(c,group).length,resettable=changedControls(c,group).filter(i=>i.tagName!=='SELECT'||![...i.options].some(o=>o.value===c.baseline.get(i.id)&&o.disabled)).length,errors=own.filter(i=>c.errors.has(i.id)).length;
    if(group.classList.contains('auto-advanced')&&$('exposureMode').value!=='auto')chip('Auto only','neutral');if(count)chip(count+' pending','amber');if(errors)chip(errors+' '+(errors===1?'error':'errors'),'red');
    group.querySelector('.group-reset').disabled=!resettable||c.busy;
  });
}
function initializeSettingsUi(){
  document.querySelectorAll('.settings-form label').forEach(label=>{
    const input=label.querySelector('input:not([type="hidden"]),select');if(!input||!input.id||['checkbox','radio'].includes(input.type))return;
    const title=document.createElement('span');title.className='field-label';title.id=input.id+'Label';
    title.textContent=[...label.childNodes].filter(n=>n.nodeType===3).map(n=>n.textContent.trim()).filter(Boolean).join(' ');
    [...label.childNodes].filter(n=>n.nodeType===3).forEach(n=>n.remove());label.prepend(title);input.setAttribute('aria-labelledby',title.id);
    const help=document.createElement('span');help.className='field-help';help.id=input.id+'Help';label.querySelectorAll(':scope > small').forEach(small=>help.append(small));
    if(input.dataset.unit){const wrapper=document.createElement('span');wrapper.className='control-with-unit';input.replaceWith(wrapper);wrapper.append(input);const unit=document.createElement('span');unit.className='control-unit';unit.id=input.id+'Unit';unit.textContent=input.dataset.unit;wrapper.append(unit);input.setAttribute('aria-describedby',unit.id);}
    if(help.textContent){label.append(help);input.setAttribute('aria-describedby',((input.getAttribute('aria-describedby')||'')+' '+help.id).trim());}
  });
  $('calibrationSetupForm').addEventListener('invalid',event=>{
    const control=event.target;let parent=control.parentElement;
    while(parent&&parent!==event.currentTarget){if(parent.tagName==='DETAILS')parent.open=true;parent=parent.parentElement;}
    fieldError(control,control.validationMessage);
  },true);
  $('calibrationSetupForm').addEventListener('input',event=>{if(event.target.hasAttribute('aria-invalid'))fieldError(event.target,event.target.validity.valid?'':event.target.validationMessage);});
  const definitions=[['algorithmForm','algorithmSaveState','algorithmReset',updateAlgorithmFields],['exposureForm','exposureSaveState','exposureReset',updateExposureFields],['encodingForm','encodingSaveState','encodingReset',updateEncodingFields]];
  definitions.forEach(([id,status,reset,updateMode])=>{
    const form=$(id),c={form,status,reset,updateMode,controls:[...form.querySelectorAll('input:not([type="hidden"]),select')],baseline:new Map(),errors:new Map(),attempted:false,loaded:false,busy:false};formControllers.set(id,c);form.noValidate=true;
    const edit=()=>{if(!c.loaded)return;updateMode();if(id==='algorithmForm')algorithmFormDirty=changedControls(c).length>0;if(id==='exposureForm')exposureFormDirty=changedControls(c).length>0;if(id==='encodingForm')encodingFormDirty=changedControls(c).length>0;const kind={algorithmForm:'algorithm',encodingForm:'encoding',exposureForm:'exposure'}[id],path=window.NuvoDeviceSettings.DEFINITIONS[kind].path;if(changedControls(c).length)window.NuvoDeviceSettings.saveDraft(path,Object.fromEntries(c.controls.map(input=>[input.id,fieldValue(input)])),configurationRevisions.get(path));else window.NuvoDeviceSettings.clearDraft(path);updateFormUi(c,true);};
    form.addEventListener('input',edit);form.addEventListener('change',edit);
    form.addEventListener('submit',event=>{c.attempted=true;if(c.busy||!c.loaded||!validateSettings(c)){event.preventDefault();event.stopImmediatePropagation();updateFormUi(c);c.controls.filter(i=>c.errors.has(i.id)).forEach(input=>{let parent=input.parentElement;while(parent&&parent!==form){if(parent.tagName==='DETAILS')parent.open=true;parent=parent.parentElement;}});c.controls.find(i=>c.errors.has(i.id))?.focus();}},true);
    form.querySelectorAll('.group-reset').forEach(button=>button.addEventListener('click',()=>{button.closest('.advanced-group').querySelectorAll('input,select').forEach(input=>{const value=c.baseline.get(input.id);if(value!==undefined){if(input.tagName==='SELECT'&&[...input.options].some(o=>o.value===value&&o.disabled))return;if(input.type==='checkbox')input.checked=value;else input.value=value;}});edit();}));
    const context={ 'matcher-validity':'Choose which pixels are accepted as valid depth.','matcher-filter':'Remove isolated regions and smooth disparity.','matcher-compute':'Balance matching quality and processing cost.','capture-limits':'Keep automatic adjustments inside a defined range.','capture-response':'Control brightness deadband and update cadence.','capture-balance':'Colour gains are separate from analogue brightness gain.','stream-size':'Use 0 for both dimensions to retain native resolution.','stream-compression':'Only the controls for the selected codec are active.'};
    form.querySelectorAll('.group-context').forEach(e=>e.textContent=context[e.closest('.advanced-group').dataset.group]||'');
    c.controls.forEach(i=>i.disabled=true);updateFormUi(c);
  });
  $('performanceTarget').addEventListener('change',event=>{analysisTarget=Number(event.target.value);renderPerformanceMonitor();});
  if('ResizeObserver' in window)new ResizeObserver(()=>drawSignals()).observe($('signalRows'));
  $('signalRows').addEventListener('pointermove',showSignalCursor);
  $('signalRows').addEventListener('pointerleave',hideSignalCursor);
  $('applyAll').addEventListener('click',()=>{for(const id of RAIL_FORMS){const c=formControllers.get(id);if(c?.loaded&&!c.busy&&changedControls(c).length)c.form.requestSubmit();}});
  $('applyDiscard').addEventListener('click',()=>{for(const id of RAIL_FORMS){const c=formControllers.get(id);if(c?.loaded&&!c.busy&&changedControls(c).length)$(c.reset).click();}});
}
// The Monitor rail applies Capture and Matcher together from one bar.
const RAIL_FORMS=['exposureForm','algorithmForm'];
const RAIL_FORM_NAMES={exposureForm:'Capture',algorithmForm:'Matcher'};
function updateApplyBar(){
  const pending=RAIL_FORMS.map(id=>{const c=formControllers.get(id);return [id,c?.loaded?changedControls(c).length:0,c?.busy];});
  const total=pending.reduce((sum,[,count])=>sum+count,0),busy=pending.some(([,,isBusy])=>isBusy);
  $('applyPending').textContent=busy?'Applying…':total?`${total} ${total===1?'change':'changes'} · ${pending.filter(([,count])=>count).map(([id,count])=>`${RAIL_FORM_NAMES[id]} ${count}`).join(' · ')}`:'No pending changes';
  $('applyAll').disabled=!total||busy;$('applyDiscard').disabled=!total||busy;
  $('applyBar').classList.toggle('pending',total>0);
}
initializeSettingsUi();
let requestedGroup=null;
try{requestedGroup=sessionStorage.getItem('nuvo-open-settings-group');sessionStorage.removeItem('nuvo-open-settings-group');}catch(_){}
if(requestedGroup){const group=[...document.querySelectorAll('[data-group]')].find(element=>element.dataset.group===requestedGroup);if(group)group.open=true;}
initializeOutputControls();
$('algorithmForm').addEventListener('input',updateDepthProfileLabel);
$('algorithmForm').addEventListener('change',updateDepthProfileLabel);
setInterval(updateHealthAge,1000);

const previewTargets=new Map([[$('encodedCanvas').closest('.sample-canvas'),'viewer'],[$('calibrationCanvas').closest('.sample-canvas'),'calibration']]);
const previewObserver=new IntersectionObserver(entries=>{
  const requested=encodedPreviewPage();
  for(const entry of entries)previewVisible[previewTargets.get(entry.target)]=entry.isIntersecting&&entry.intersectionRatio>=0.01;
  if(requested!==encodedPreviewPage())restartStreams();
},{threshold:0.01});
for(const target of previewTargets.keys())previewObserver.observe(target);
document.addEventListener('visibilitychange',restartStreams);
setInterval(()=>{const status=receivingStatus();$('viewerReceiving').textContent=status;if(!status.startsWith('Receiving:'))$('viewerRate').textContent=`Requested: ${previewCadence} frames/s · ${status}`;},500);
window.addEventListener('pageshow',event=>{pageActive=true;if(event.persisted)restoreSession();});
window.addEventListener('pagehide',()=>{pageActive=false;restartStreams();});
updateAlgorithmFields();
updateExposureFields();
updateEncodingFields();
restoreSession();
setInterval(()=>{if(!document.hidden)refreshHealth();},2000);
setInterval(()=>{if(!document.hidden){refreshTransport();refreshEncoding();refreshStereo();refreshExposure();refreshCapabilities();refreshSetupStatus();}},5000);
document.addEventListener('visibilitychange',()=>{if(!document.hidden){refreshHealth();refreshTransport();refreshEncoding();refreshStereo();refreshExposure();refreshCapabilities();}});
setInterval(()=>{if(encodedFrameAt){const age=(Date.now()-encodedFrameAt)/1000;$('encodedAge').textContent=age<1?'Updated now':`${age.toFixed(1)} s old`;$('encodedAge').classList.toggle('error',age>2);}if(calibrationDetect&&Date.now()-calibrationDetectAt>CALIBRATION_DETECT_STALE_MS){calibrationDetect=null;resetCalibrationHold();drawCalibrationOverlay();}},250);

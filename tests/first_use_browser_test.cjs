/* Render the actual console against deterministic API fixtures; no Pi is touched. */
const assert=require('node:assert/strict'),http=require('node:http'),fs=require('node:fs'),path=require('node:path'),crypto=require('node:crypto');
const {chromium}=require(process.env.NUVO_PLAYWRIGHT_MODULE||'playwright-core');
const root=path.resolve(__dirname,'..'),out=path.join(root,'output/first-use-browser');fs.mkdirSync(out,{recursive:true});
let sequence=0,invalid=false,pending=false,readinessOverride=null,holdFrames=false,externalDemand=false,externalDemandRate=2,pairedSupported=true,encodingPostDelay=0,telemetry=false,rightExposure=4000;
let calSession=null,calDetectSeq=0,calSolveAttempts=0,calRejectNext=false;
const requests={raw:[],encoded:0,configurationWrites:[],detect:0,captures:0};
// Synthetic inventory for UI state coverage only; the real-gateway suite uses host discovery.
const fixtureAddress=address=>({family:address.includes(':')?'ipv6':'ipv4',address,gateway_listening:true,scope_required:false});
const fixtureInterface=(name,addresses)=>({name,admin_up:true,carrier:true,addresses:addresses.map(fixtureAddress)});
const defaultPaths=()=>({
  ethernet:{state:'available',interfaces:[fixtureInterface('eth0',['192.0.2.10','192.0.2.11'])],products_permitted:true,raw_products_permitted:true,encoded_products_permitted:true,policy_kind:'ethernet'},
  usb_device:{state:'unavailable',interfaces:[],products_permitted:true,raw_products_permitted:true,encoded_products_permitted:true,policy_kind:'usb_ethernet',provisioned:false,controller_present:false,bound:false,host_connected:false},
  wifi:{state:'available',interfaces:[fixtureInterface('wlan0',['198.51.100.20'])],products_permitted:true,raw_products_permitted:true,encoded_products_permitted:true,policy_kind:'wifi'}
});
let fixturePaths=defaultPaths();
const defaultConnection=()=>({kind:'ethernet',path:'ethernet',interface:'eth0',local_address:'192.0.2.10',interface_scope:'camera',products_permitted:true,raw_products_permitted:true,encoded_products_permitted:true,qualified_link:false,budget_is_measured_capacity:false,resource_budget_bytes_per_second:20000000});
let fixtureConnection=defaultConnection();
const encoding=JSON.parse(fs.readFileSync(path.join(root,'config/encoding.json')));encoding.mode='both';encoding.codec='jpeg';
const jpeg=Buffer.from('/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAYEBQYFBAYGBQYHBwYIChAKCgkJChQODwwQFxQYGBcUFhYaHSUfGhsjHBYWICwgIyYnKSopGR8tMC0oMCUoKSj/2wBDAQcHBwoIChMKChMoGhYaKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCgoKCj/wAARCAAMABADASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwDzHSfCnT93+ldnpPhTp+7/AErttJ062+X5K7PSdOtuPkrzsdndTUy4V4iq+6f/2Q==','base64');
const encodingRevision=()=>crypto.createHash('sha256').update(JSON.stringify(encoding)).digest('hex');
const metadataBase={schema_version:1,device_uuid:'22'.repeat(16),run_uuid:'11'.repeat(16),capture_epoch:1,configuration_epoch:1,calibration_sha256:'ab'.repeat(32),calibration_authority:0};
function packet(names){
  const width=728,height=544,pieces=[],products=[];let offset=0;sequence++;
  for(const kind of names){const numeric=kind==='depth'||kind==='disparity',length=width*height*(numeric?4:1),data=Buffer.alloc(length);
    for(let i=0;i<width*height;i++){const x=i%width,y=Math.floor(i/width),valid=x>30&&x<width-30&&y>20&&y<height-20&&!invalid;
      if(numeric)data.writeFloatLE(valid?1+4*x/width:NaN,i*4);else data[i]=kind==='validity'?(valid?1:0):Math.round(40+170*((x+y)%120)/120);}
    pieces.push(data);products.push({kind,format:numeric?'float32_le':kind==='validity'?'uint8':'gray8',width,height,offset,length});offset+=length;}
  const metadata=Buffer.from(JSON.stringify({...metadataBase,capture_sequence:sequence,capture_time_ns:sequence*1000000000,products}));
  const header=Buffer.alloc(32);header.write('NUV1');header.writeUInt16BE(1,4);header.writeUInt16BE(5,8);header.writeUInt32BE(metadata.length,12);header.writeBigUInt64BE(BigInt(offset),16);header.writeBigUInt64BE(BigInt(sequence),24);
  return Buffer.concat([header,metadata,...pieces]);
}
function picturePacket(){
  sequence++;
  const numeric=encoding.source==='depth'||encoding.source==='disparity';
  const mapping=numeric?{value_mapping:'invalid0_linear8_255',value_unit:encoding.source==='depth'?'m':'px',value_at_min_code:encoding.source==='depth'?12.2:0,value_at_max_code:encoding.source==='depth'?0.2:96}:{};
  const metadata=Buffer.from(JSON.stringify({...metadataBase,capture_sequence:sequence,capture_time_ns:sequence*1000000000,
    source:encoding.source,codec:'jpeg',codec_string:'jpeg',mime_type:'image/jpeg',width:16,height:12,keyframe:true,
    encode_ms:.1,encoding_applied_revision:encodingRevision(),encoding_configuration_generation:1,...mapping}));
  const header=Buffer.alloc(32);header.write('NVE1');header.writeUInt16BE(1,4);header.writeUInt16BE(1,6);header.writeUInt32BE(metadata.length,8);
  header.writeBigUInt64BE(BigInt(jpeg.length),12);header.writeBigUInt64BE(BigInt(sequence),20);
  return Buffer.concat([header,metadata,jpeg]);
}
const server=http.createServer((request,response)=>{
  const url=new URL(request.url,'http://localhost');const json=(value,status=200,revision='a'.repeat(64))=>{response.writeHead(status,{'content-type':'application/json',ETag:`"${revision}"`});response.end(JSON.stringify(value));};
  if(url.pathname==='/api/v1/session')return json({csrf:'f'.repeat(64)});
  if(url.pathname==='/api/v1/setup/status')return json({result:{schema_version:1,display_name:'First-use test fixture',phase:'installed',calibration_state:'pending',engineering:!pending,calibration_readiness:readinessOverride||{state:pending?'calibration_needed':'preview_enabled',label:pending?'Calibration needed':'Preview enabled',message:pending?'Capture is waiting for calibration or explicit preview.':'Distance accuracy remains unverified.',next_action:pending?'Import calibration or deliberately enable preview.':'Continue evaluation or import accepted calibration.',accepted:false}}});
  if(url.pathname==='/api/v1/health')return pending?json({error:'capture waiting for calibration'},503):json({...metadataBase,status:'running',profile_id:'balanced_728x544_10',left_camera_id:'cam-left-0',right_camera_id:'cam-right-1',capture_sequence:sequence,image_width:728,image_height:544,depth_width:728,depth_height:544,capture_target_hz:10,processing_ms:42,rectification_ms:6,stereo_preprocess_ms:2,stereo_match_ms:28,stereo_postprocess_ms:4,depth_published:sequence,published_frames:sequence,exposure_mode:'manual',stereo_backend:'opencv_sgbm_cpu',encoding_active:externalDemand,preview_demand_cadence_hz:externalDemand?externalDemandRate:0,
    left_reported_exposure_us:4000,right_reported_exposure_us:rightExposure,left_reported_analogue_gain:1.2,right_reported_analogue_gain:1.2,requested_exposure_us:4000,requested_analogue_gain:1.2,
    left_sensor_sequence_gaps:0,right_sensor_sequence_gaps:0,publication_sequence_gaps:12,...(telemetry?{soc_temperature_c:61.5,throttle_flags:0x50000,cpu_frequency_mhz:2400}:{})});
  if(url.pathname==='/api/v1/capabilities')return json({paired_stream:{supported:pairedSupported},products:['left_rectified','right_rectified','depth','disparity','validity','left_mono'],connection:fixtureConnection});
  if(url.pathname==='/api/v1/encoding'){
    if(request.method==='POST'){
      requests.configurationWrites.push(url.pathname);
      if(request.headers['if-match']!==`"${encodingRevision()}"`)return json({error:'Configuration changed; reload before saving.'},412);
      let body='';request.on('data',chunk=>{body+=chunk;if(body.length>65536)request.destroy()});
      request.on('end',()=>{const apply=()=>{try{Object.assign(encoding,JSON.parse(body));json(encoding,202,encodingRevision())}catch(_){json({error:'Invalid fixture configuration'},400)}};if(encodingPostDelay)setTimeout(apply,encodingPostDelay);else apply();});return;
    }
    response.writeHead(200,{'content-type':'application/json',ETag:`"${encodingRevision()}"`});return response.end(JSON.stringify(encoding));
  }
  if(url.pathname==='/api/v1/stereo'||url.pathname==='/api/v1/exposure')return json(JSON.parse(fs.readFileSync(path.join(root,'config',url.pathname.endsWith('stereo')?'stereo.json':'exposure.json'))));
  if(url.pathname==='/api/v1/transport')return json({fixture:true,preference:'auto',wifi_enabled:true,wifi_enabled_explicit:true,transaction:{status:'no_pending_change'},connection:fixtureConnection,listener:{address:'0.0.0.0',port:server.address().port,family:'ipv4'},paths:fixturePaths});
  if(url.pathname.startsWith('/api/v1/transport/')&&request.method==='POST')requests.configurationWrites.push(url.pathname);
  if(url.pathname==='/api/v1/frame/latest'){
    requests.raw.push({products:url.searchParams.get('products'),cadence:Number(url.searchParams.get('cadence_hz'))});
    if(encoding.mode==='encoded')return json({error:'Uncompressed network data is off'},403);
    if(pending||holdFrames)return json({error:'capture waiting for calibration'},503);
    response.writeHead(200,{'content-type':'application/octet-stream'});return response.end(packet((url.searchParams.get('products')||'left_mono').split(',')));
  }
  if(url.pathname==='/api/v1/encoded/latest'){
    requests.encoded++;
    if(encoding.mode==='raw'||pending||holdFrames)return json({error:'Picture preview unavailable'},503);
    response.writeHead(200,{'content-type':'application/octet-stream'});return response.end(picturePacket());
  }
  if(url.pathname==='/api/v1/calibration/session'&&request.method==='POST'){
    let body='';request.on('data',c=>body+=c);request.on('end',()=>{
      const cfg=JSON.parse(body);calSolveAttempts=0;calDetectSeq=0;calRejectNext=false;
      calSession={schema_version:1,session_id:'c'.repeat(32),state:'collecting',accepted_pairs:0,rejected_pairs:0,required_pairs:12,target:cfg.target,thresholds:{...cfg.thresholds,minimum_pairs:12},
        coverage:{score:0,occupied_cells:0,occupied_cell_indices:[],cell_counts:[0,0,0,0,0,0,0,0,0],total_cells:9,size_bands:[],size_band_counts:{near:0,mid:0,far:0},outer_boxes_left:[],outer_boxes_right:[],corner_counts_left:[0,0,0,0],corner_counts_right:[0,0,0,0],corner_box:{width_fraction:0.18,height_fraction:0.19,target_corners:8},max_radius_left:0,max_radius_right:0},
        captures:[],capture_summaries:[],capture_history_total:0,validation:null,bundle_id:null,active:false,message:'Position the ChArUco board in both cameras.'};
      json({status:'ok',result:calSession});
    });return;
  }
  if(url.pathname==='/api/v1/calibration'&&request.method==='GET'){
    return calSession?json({status:'ok',result:calSession}):json({status:'error',error:'session not found'},400);
  }
  if(url.pathname==='/api/v1/calibration/detect'&&request.method==='GET'){
    requests.detect++;
    if(!calSession)return json({status:'error',code:'session_not_found',error:'session not found'},400);
    calDetectSeq++;
    const cornersL=[[0,40,30],[1,90,30],[2,40,75],[3,90,75],[4,140,75],[5,90,120]];
    const cornersR=[[0,35,30],[1,85,30],[2,35,75],[3,85,75],[4,135,75],[5,85,120]];
    return json({status:'ok',result:{schema_version:1,session_id:calSession.session_id,capture_sequence:100+calDetectSeq,capture_time_ns:(100+calDetectSeq)*250000000,width:728,height:544,common_corners:16,minimum_shared_corners:12,quality_ok:true,duplicate:false,ready_to_capture:true,reasons:[],left_corners:cornersL,right_corners:cornersR,common_ids:[0,1,2,3,4,5],metrics:{left:{sharpness:180,mean_luma:130,clipped_fraction:0,board_area_fraction:0.15,center_x:0.15,center_y:0.15,angle_deg:0,max_radius_fraction:0.9,corner_counts:[4,0,0,0]},right:{sharpness:175,mean_luma:128,clipped_fraction:0,board_area_fraction:0.14,center_x:0.14,center_y:0.15,angle_deg:0,max_radius_fraction:0.88,corner_counts:[4,0,0,0]}}}});
  }
  if(url.pathname==='/api/v1/calibration/capture'&&request.method==='POST'){
    requests.captures++;
    let body='';request.on('data',c=>body+=c);request.on('end',()=>{
      if(!calSession)return json({status:'error',error:'session not found'},400);
      const rejected=calRejectNext;calRejectNext=false;
      const idx=calSession.capture_history_total+1;
      if(rejected){
        calSession.rejected_pairs++;
        const entry={capture_id:`cap${idx}`,accepted:false,common_corners:6,reasons:['left target is blurred'],quality:{left:{center_x:0.5,center_y:0.5,max_radius_fraction:0.4,corner_counts:[0,0,0,0]},right:{center_x:0.5,center_y:0.5,max_radius_fraction:0.4,corner_counts:[0,0,0,0]}}};
        calSession.captures=[entry];calSession.capture_summaries.push({index:idx,capture_id:entry.capture_id,accepted:false,common_corners:6,reasons:entry.reasons,center_x:0.5,center_y:0.5,corner_counts_left:[0,0,0,0],corner_counts_right:[0,0,0,0],max_radius_left:0.4,max_radius_right:0.4});
        calSession.capture_history_total=idx;calSession.message=entry.reasons[0];
      }else{
        calSession.accepted_pairs=12;calSession.state='ready';
        calSession.coverage={score:0.92,occupied_cells:9,occupied_cell_indices:[0,1,2,3,4,5,6,7,8],cell_counts:[2,1,2,1,2,1,1,1,1],total_cells:9,size_bands:['far','mid','near'],size_band_counts:{near:3,mid:6,far:3},outer_boxes_left:[0,1,2,3,5,6,7,8],outer_boxes_right:[0,1,2,3,5,6,7,8],corner_counts_left:[9,8,8,10],corner_counts_right:[8,9,8,8],corner_box:{width_fraction:0.18,height_fraction:0.19,target_corners:8},max_radius_left:0.93,max_radius_right:0.91};
        const entry={capture_id:`cap${idx}`,accepted:true,common_corners:16,reasons:[],quality:{left:{center_x:0.15,center_y:0.15,max_radius_fraction:0.93,corner_counts:[4,0,0,0]},right:{center_x:0.14,center_y:0.15,max_radius_fraction:0.91,corner_counts:[4,0,0,0]}}};
        calSession.captures=[entry];calSession.capture_summaries.push({index:idx,capture_id:entry.capture_id,accepted:true,common_corners:16,reasons:[],center_x:0.15,center_y:0.15,corner_counts_left:[4,0,0,0],corner_counts_right:[4,0,0,0],max_radius_left:0.93,max_radius_right:0.91});
        calSession.capture_history_total=idx;delete calSession.last_error;calSession.message='Capture set is ready to solve.';
      }
      json({status:'ok',result:calSession});
    });return;
  }
  if(url.pathname==='/api/v1/calibration/solve'&&request.method==='POST'){
    let body='';request.on('data',c=>body+=c);request.on('end',()=>{
      if(!calSession)return json({status:'error',error:'session not found'},400);
      calSolveAttempts++;
      if(calSolveAttempts===1){
        calSession.state='failed';calSession.last_error={operation:'solve',message:'both lens models fold or fail inversion across the sensor; add edge poses',interrupted:false};
        calSession.message='Calibration solve failed: '+calSession.last_error.message;
        return json({status:'error',error:calSession.last_error.message},400);
      }
      delete calSession.last_error;calSession.state='passed';calSession.bundle_id='b'.repeat(64);
      calSession.validation={schema_version:1,status:'pass',accepted_pairs:12,training_pairs:10,holdout_pairs:2,outlier_capture_ids:[],left_rms_px:0.21,right_rms_px:0.23,stereo_rms_px:0.24,distortion_model:'rational_polynomial',lens_domain_audit:{left:{passed:true},right:{passed:true}},rectified_vertical_error_p95_px:0.18,rectified_vertical_error_max_px:0.31,baseline_m:0.1002,baseline_absolute_error_m:0.0002,accuracy_note:'Geometric fit and baseline scale passed.'};
      calSession.message='Calibration passed and is ready to save or activate.';
      json({status:'ok',result:calSession});
    });return;
  }
  if(url.pathname==='/api/v1/calibration/preview/left'||url.pathname==='/api/v1/calibration/preview/right'){
    response.writeHead(200,{'content-type':'image/jpeg'});return response.end(jpeg);
  }
  if(url.pathname.startsWith('/api/'))return json({},404);
  const name=url.pathname==='/'?'index.html':url.pathname.slice(1),file=path.join(root,'web',name);
  if(!file.startsWith(path.join(root,'web')+path.sep)||!fs.existsSync(file)){response.writeHead(404);return response.end();}
  response.setHeader('content-type',name.endsWith('.js')?'text/javascript':name.endsWith('.css')?'text/css':name.endsWith('.json')?'application/json':name.endsWith('.ttf')?'font/ttf':'text/html');response.end(fs.readFileSync(file));
});
server.on('upgrade',(request,socket)=>{socket.on('error',()=>{});socket.end('HTTP/1.1 426 Upgrade Required\r\nConnection: close\r\n\r\n');});
(async()=>{
  await new Promise(resolve=>server.listen(0,'127.0.0.1',resolve));
  if(process.argv.includes('--serve-only')){console.log(JSON.stringify({fixture:true,origin:`http://127.0.0.1:${server.address().port}/`,mode:'synthetic polling only'}));return;}
  const executable=process.env.BROWSER_EXECUTABLE||(process.platform==='win32'?'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe':undefined);
  const browser=await chromium.launch({headless:true,...(executable?{executablePath:executable}:{})});
  let context,page;const errors=[],consoleIssues=[],faviconRequests=[],checks=[];
  try{
    context=await browser.newContext({acceptDownloads:true,viewport:{width:1440,height:1050}});
    await context.tracing.start({screenshots:true,snapshots:true,sources:true});page=await context.newPage();
    page.on('pageerror',error=>errors.push(error.stack||error.message));
    page.on('console',msg=>{const text=msg.text();if(msg.type()==='error'&&(/Pattern attribute|Invalid regular expression|favicon\.ico/i.test(text)))consoleIssues.push(text);});
    page.on('request',req=>{if(new URL(req.url()).pathname==='/favicon.ico')faviconRequests.push(req.url());});const url=`http://127.0.0.1:${server.address().port}/`;
    const active=()=>page.locator('.page.active').getAttribute('id');
    await page.goto(url);
    for(const id of ['exposureForm','algorithmForm','encodingForm'])assert.equal(await page.locator(`#${id} button[type="submit"]`).count(),1,`${id} must retain its submit control after HTML parser repair`);
    await page.waitForFunction(()=>document.querySelector('#connection').textContent==='Live');
    assert.deepEqual(await page.locator('nav [data-page]').evaluateAll(items=>items.map(item=>item.dataset.page)),['monitor','calibrate','outputs','system']);
    assert.equal(await active(),'monitor','hashless URLs land on Monitor');
    assert.equal(await page.locator('#overview').count(),0,'the Overview page is removed');
    assert.equal(await page.textContent('#deviceName'),'First-use test fixture');
    await page.waitForFunction(()=>/ETH 192\.0\.2\.10/.test(document.querySelector('#deviceLink').textContent));
    assert.equal(await page.textContent('#calibrationState'),'Preview enabled');
    assert.equal(await page.textContent('#calibrationHash'),'abababab');
    assert(await page.evaluate(()=>{const header=document.querySelector('header').getBoundingClientRect(),nav=document.querySelector('nav').getBoundingClientRect(),view=document.querySelector('#viewerPicture').getBoundingClientRect(),rail=document.querySelector('#inspector').getBoundingClientRect();return nav.top>=header.top&&nav.bottom<=header.bottom+1&&rail.left>=view.right&&rail.top<=view.top;}),'desktop tabs live in the header and the settings rail sits beside the viewport');
    checks.push('Monitor default landing','header identity and calibration status','desktop header tabs and settings rail');
    for(const [legacy,destination] of Object.entries({overview:'monitor',viewer:'monitor',network:'outputs',device:'system',calibration:'calibrate','unknown-section':'monitor'})){
      await page.goto(url+'#'+legacy);assert.equal(await active(),destination,`#${legacy} opens ${destination}`);
      assert.equal(await page.locator('nav [aria-current="page"]').getAttribute('data-page'),destination);
    }
    for(const [legacy,destination] of Object.entries({exposure:'monitor',algorithm:'monitor',streaming:'system',diagnostics:'system'})){
      await page.goto(url+'#'+legacy);assert.equal(await active(),destination);
      await page.waitForFunction(id=>{const section=document.querySelector('#'+id).getBoundingClientRect();return section.top<innerHeight&&section.bottom>0;},legacy);
    }
    checks.push('legacy page and section links resolve to the new layout');

    const rawAttempts=[];
    page.on('request',request=>{if(new URL(request.url()).pathname==='/api/v1/frame/latest')rawAttempts.push(request.url())});
    page.on('websocket',socket=>{if(new URL(socket.url()).pathname==='/api/v1/stream')rawAttempts.push(socket.url())});
    await page.evaluate(()=>localStorage.setItem('nuvo-output-selection',JSON.stringify({enabled:true,products:['depth','validity'],cadence_hz:30,delivery:'auto',preview:true,preview_cadence_hz:30})));
    await page.goto(url+'#monitor');await page.reload();
    await page.waitForFunction(()=>document.querySelector('#viewerReceiving').textContent.includes('JPEG picture'));
    assert.equal(await page.inputValue('#liveCadence'),'5');
    assert(await page.locator('#encodedCanvas').evaluate(canvas=>canvas.getBoundingClientRect().height>=220));
    assert.match(await page.textContent('#viewerConnection'),/Ethernet/);
    assert.equal(await page.locator('[data-view-source="left_color"]').getAttribute('aria-pressed'),'true','the active shared source is pressed');
    await page.waitForFunction(()=>document.querySelector('#frameRate').textContent.includes('fps'));
    await page.waitForFunction(()=>document.querySelector('#performanceStages').children.length===5);
    assert.match(await page.textContent('#performanceBottleneck'),/Stereo match/);
    assert.match(await page.textContent('#exposureReported'),/4000.*4000.*µs/);
    assert.equal(await page.locator('#exposureReported').evaluate(e=>e.closest('.pair-row').classList.contains('mismatch')),false);
    assert(!(await page.isVisible('#socSignalRow')),'SoC row stays hidden when unreported');
    await page.screenshot({path:path.join(out,'monitor-desktop.png')});
    rightExposure=4200;telemetry=true;await page.evaluate(()=>refreshHealth());
    assert.equal(await page.locator('#exposureReported').evaluate(e=>e.closest('.pair-row').classList.contains('mismatch')),true,'a left/right exposure difference is flagged');
    assert.match(await page.textContent('#exposureReported'),/Δ 200/);
    assert(await page.isVisible('#socSignalRow'),'SoC row appears when reported');
    assert.match(await page.textContent('#thermalValue'),/61\.5.*°C.*2400 MHz/);assert(!(await page.isVisible('#thermalEmpty')));
    assert.match(await page.textContent('#throttleValue'),/Earlier: under-voltage, throttled/);
    rightExposure=4000;await page.evaluate(()=>refreshHealth());
    await page.evaluate(()=>refreshHealth());
    assert.match(await page.textContent('#gapPublication'),/^\d+\.\d \/s$/,'requested skips show a windowed rate, not the lifetime counter');
    assert.match(await page.getAttribute('#gapPublication','title'),/^12 since the service started/);
    assert.doesNotMatch(await page.textContent('#algorithmActive'),/_/,'matcher state is described in words');
    assert.match(await page.textContent('#algorithmActive'),/^Running · OpenCV SGBM on CPU · configured SGBM/);
    assert.equal(await page.textContent('#encodingError'),'','automatic reconnects are not reported as errors');
    checks.push('requested skips rate with lifetime tooltip','matcher state in plain words','reconnect notice is not an error');
    checks.push('legacy saved numeric selection never creates raw browser demand','Monitor defaults to decoded JPEG','permanent large preview rectangle','actual camera connection beside preview','signal strip renders rate, stages and left/right telemetry','left/right mismatch is flagged','SoC telemetry provision renders when reported');

    await page.click('#viewerPause');const pausedRequests=requests.encoded;
    assert(await page.locator('#encodedCanvas').evaluate(c=>c.closest('.sample-canvas').classList.contains('has-frame')),'paused preview keeps its last picture');
    await page.waitForTimeout(800);assert.equal(requests.encoded,pausedRequests,'local pause stops encoded fallback polling');
    assert(await page.isVisible('#encodedCanvas'));assert.match(await page.textContent('#encodedEmptyState'),/Paused/);
    externalDemand=true;await page.evaluate(()=>refreshHealth());assert.match(await page.textContent('#sharedEncoderActivity'),/active.*2 frames\/s.*other clients/);
    await page.click('#viewerPause');await page.waitForFunction(()=>document.querySelector('#viewerReceiving').textContent.includes('JPEG picture'));
    checks.push('local pause releases only browser demand','paused rectangle stays visible','shared activity remains truthful for external clients','resume preview');
    await page.evaluate(()=>{Object.defineProperty(document,'hidden',{configurable:true,value:true});document.dispatchEvent(new Event('visibilitychange'));});const hiddenRequests=requests.encoded;await page.waitForTimeout(800);assert.equal(requests.encoded,hiddenRequests,'visibility handler releases encoded demand');
    await page.evaluate(()=>{delete document.hidden;document.dispatchEvent(new Event('visibilitychange'));});await page.waitForFunction(()=>document.querySelector('#viewerReceiving').textContent.includes('JPEG picture'));checks.push('hidden-tab visibility event stops demand and visible event resumes');
    for(const destination of ['outputs','system']){
      await page.click(`nav [data-page="${destination}"]`);const before=requests.encoded;await page.waitForTimeout(800);assert.equal(requests.encoded,before,`${destination} must have no preview demand`);
    }

    await page.click('nav [data-page="outputs"]');
    const writes=requests.configurationWrites.length,encodedBeforeRecipe=requests.encoded;
    assert.equal(await page.locator('#outputDestination').count(),0,'raw output choices belong only to My application');
    assert.deepEqual(await page.locator('[name="outputPath"]').evaluateAll(items=>items.map(item=>item.parentElement.querySelector('span').childNodes[0].textContent)),['Ethernet','USB 2.0','WLAN']);
    assert.equal(await page.locator('#outputConnectionAdvanced').evaluate(element=>element.open),false);
    for(const [preset,rate] of [['camera','5'],['stereo','1'],['depth','2']]){await page.check(`[name="outputTask"][value="${preset}"]`);assert.equal(await page.inputValue('#outputCadence'),rate);}
    assert.match(await page.textContent('#outputSpecTable'),/Depth · float32 metres.*728 × 544.*float32 m.*2 fps/s);
    await page.locator('#outputAdvanced > summary').click();await page.click('[name="outputProduct"][value="validity"]');assert(await page.isChecked('[name="outputProduct"][value="validity"]'));
    await page.check('#outputPictureEnabled');assert.equal(await page.inputValue('#outputPictureCadence'),'2');
    assert.match(await page.textContent('#outputSpecTable'),/Encoded picture/);
    await page.selectOption('#outputDelivery','exact');assert(await page.isDisabled('#outputApply'));assert.match(await page.textContent('#outputWarning'),/best-effort capture association/);await page.selectOption('#outputDelivery','best_effort');
    assert(await page.locator('#outputPictureCadence').evaluate(input=>input.readOnly));assert.match(await page.textContent('#outputPictureRateNote'),/same requested rate/);
    await page.click('#outputApply');assert.match(await page.textContent('#outputRecipe'),/client.paired_frames\(products=\("depth", "validity"\)/);
    assert.match(await page.textContent('#outputRecipe'),/client.claim\(os.environ\["NUVO_TOKEN"\]\)/);
    assert.match(await page.textContent('#outputRecipe'),/connect_address="192.0.2.10"/);
    assert.match(await page.textContent('#outputRecipe'),/connection.get\("local_address"\)/);
    await page.evaluate(()=>refreshCapabilities());assert(await page.isVisible('#outputRecipe'),'unchanged capability refresh keeps generated code');
    assert.equal(requests.configurationWrites.length,writes);assert.equal(requests.encoded,encodedBeforeRecipe);
    assert.match(await page.textContent('#outputScope'),/My application only/);
    pairedSupported=false;await page.evaluate(()=>refreshCapabilities());assert(await page.isDisabled('#outputApply'));assert.match(await page.textContent('#outputWarning'),/Paired outputs are unavailable/);pairedSupported=true;await page.evaluate(()=>refreshCapabilities());assert(!(await page.isDisabled('#outputApply')));checks.push('legacy gateway cannot generate unsupported paired subscription');
    checks.push('exact three physical delivery names','advanced details collapsed','deterministic application recipe rates','depth always includes validity','receive table lists products, grids and rates','simultaneous picture plus numeric recipe','authenticated selected-endpoint validation','recipe has no subscription or settings side effects','recipe survives unchanged refresh');
    await page.check('[name="outputPath"][value="usb_device"]');assert(await page.isDisabled('#outputApply'));assert.match(await page.textContent('#outputPathStatus'),/setup required/);
    await page.check('[name="outputPath"][value="wifi"]');fixturePaths.wifi.raw_products_permitted=false;fixturePaths.wifi.products_permitted=false;await page.evaluate(()=>refreshTransport());
    assert(await page.isDisabled('#outputApply'),'numeric WLAN permission is independently enforced');
    await page.uncheck('#outputDataEnabled');assert(!(await page.isDisabled('#outputApply')),'encoded WLAN remains permitted');
    await page.click('#outputApply');assert.match(await page.textContent('#outputRecipe'),/client.encoded_frames\(cadence_hz=2\)/);
    await page.check('#outputDataEnabled');await page.uncheck('#outputPictureEnabled');await page.click('#outputUsePicture');assert(await page.isChecked('#outputDataEnabled'),'adding picture cannot silently remove numeric data');assert(await page.isChecked('#outputPictureEnabled'));
    fixturePaths.wifi.raw_products_permitted=true;fixturePaths.wifi.products_permitted=true;await page.evaluate(()=>refreshTransport());
    await page.check('[name="outputPath"][value="ethernet"]');await page.fill('#outputCadence','3');await page.click('nav [data-page="monitor"]');await page.click('nav [data-page="outputs"]');assert.equal(await page.inputValue('#outputCadence'),'3');await page.click('#outputDiscard');assert.equal(await page.inputValue('#outputCadence'),'2');
    checks.push('unavailable USB is honest','WLAN picture allowed with raw permission off','adding encoded picture preserves numeric selection','application drafts survive navigation and discard');
    fixturePaths.ethernet.interfaces.push({name:'down0',admin_up:false,carrier:true,addresses:[fixtureAddress('192.0.2.30')]},{name:'idle0',admin_up:true,carrier:false,addresses:[fixtureAddress('192.0.2.31')]});
    fixturePaths.ethernet.interfaces[0].addresses.push(fixtureAddress('fe80::1'),fixtureAddress('fe90::2'),fixtureAddress('febf::3'),fixtureAddress('fe80::4%eth0'));
    await page.evaluate(()=>refreshTransport());assert.deepEqual(await page.locator('#outputPathAddress option').evaluateAll(items=>items.map(item=>item.value)),['192.0.2.10','192.0.2.11']);
    fixturePaths.ethernet.interfaces[0].addresses=fixturePaths.ethernet.interfaces[0].addresses.filter(item=>item.address!=='192.0.2.10');await page.evaluate(()=>refreshTransport());assert(await page.isDisabled('#outputApply'));assert.match(await page.locator('#outputPathAddress option:checked').textContent(),/no longer reported/);
    fixturePaths=defaultPaths();fixtureConnection={...defaultConnection(),path:'usb_host_adapter',interface:'usb-host0'};await page.evaluate(()=>refreshCapabilities());assert.match(await page.textContent('#outputConnection'),/adapter.*not USB-C/);fixtureConnection=defaultConnection();await page.evaluate(()=>refreshCapabilities());
    checks.push('only active unscoped served addresses offered','stale selected IP disables code instead of rerouting','USB host adapter is not called USB-C device');

    await page.goto(url+'#calibration');assert.equal(await active(),'calibrate');await page.locator('#calibrationCanvas').scrollIntoViewIfNeeded();await page.waitForFunction(()=>document.querySelector('#calibrationCanvas').closest('.sample-canvas').classList.contains('live'));
    assert(await page.isVisible('#calibrationCanvas'),'positioning preview exists without a calibration session');
    assert.equal(await page.inputValue('#calibrationPreviewSide'),'raw_stereo','Calibrate defaults positioning view to raw_stereo');
    assert.match(await page.textContent('#calibrationBoardSummary'),/Board 7 × 5 · square 30 mm/);
    const beforePositioning=requests.configurationWrites.length,originalSource=encoding.source;await page.selectOption('#calibrationPreviewSide','right_color');assert.equal(requests.configurationWrites.length,beforePositioning);await page.click('#calibrationEnablePreview');await page.waitForFunction(()=>document.querySelector('#calibrationPreviewSideLabel').textContent.includes('right color'));assert.equal(encoding.codec,'jpeg');
    assert.equal(await page.locator('#calibrationTargetGuide').evaluate(g=>g.classList.contains('split')),false,'single-camera pictures get no centre split');
    encoding.jpeg_quality=41;await page.evaluate(()=>refreshEncoding());await page.click('#calibrationRestorePreview');await page.waitForFunction(source=>document.querySelector('#calibrationPreviewSideLabel').textContent.includes(source.replaceAll('_',' ')),originalSource);assert.equal(encoding.jpeg_quality,41);checks.push('calibration source changes require apply and preserve codec','restoring positioning source preserves newer quality settings');
    await page.selectOption('#calibrationPreviewSide','raw_stereo');await page.click('#calibrationEnablePreview');await page.waitForFunction(()=>document.querySelector('#calibrationPreviewSideLabel').textContent.includes('raw stereo'));
    assert.equal(await page.locator('#calibrationTargetGuide').evaluate(g=>g.classList.contains('split')),true,'side-by-side pictures get the centre split');assert(!(await page.isVisible('#calibrationSourceHint')));
    await page.click('#calibrationSetupForm button[type="submit"]');await page.waitForFunction(()=>!document.querySelector('#calibrationWorkspace').hidden);
    assert(!(await page.isVisible('#calibrationTargetGuide')),'generic dashed guide hides once guided session starts');
    assert.equal(await page.locator('#calibrationAutoToggle').getAttribute('aria-pressed'),'true','auto-capture starts armed on new session');
    await page.waitForFunction(()=>document.querySelector('#calibrationOuterCorners').textContent==='8 / 8',null,{timeout:10000});
    assert(requests.detect>=2&&requests.captures>=1,'live detection steadiness triggered automatic capture');
    assert.equal(await page.locator('#calibrationAutoToggle').getAttribute('aria-pressed'),'false','auto-capture auto-pauses once all 8 corners and coverage targets are met');
    assert.match(await page.textContent('#calibrationNextHint'),/All 8 corners and coverage targets met/);
    assert.equal(await page.locator('#calibrationOverlay').evaluate(c=>c.getContext('2d').getImageData(0,0,c.width,c.height).data.some((v,i)=>i%4===3&&v>0)),true,'vector overlay draws corner boxes and ChArUco detections');
    await page.screenshot({path:path.join(out,'calibrate-guided-desktop.png')});
    calRejectNext=true;const beforeSpace=requests.captures;await page.locator('#calibrateTitle').click();await page.keyboard.press('Space');
    await page.waitForFunction(prev=>document.querySelectorAll('#calibrationCaptureLog tr').length>prev,beforeSpace);
    assert.match(await page.textContent('#calibrationCaptureLog'),/left target is blurred/,'capture_summaries surfaces rejection reason');
    await page.click('#calibrationSolve');await page.waitForFunction(()=>!document.querySelector('#calibrationSolveError').hidden);
    assert.match(await page.textContent('#calibrationSolveError'),/both lens models fold/);
    assert(!(await page.isDisabled('#calibrationSolve')),'Solve remains retryable after a solve failure');
    await page.click('#calibrationSolve');await page.waitForFunction(()=>!document.querySelector('#calibrationResults').hidden);
    assert.equal(await page.textContent('#calibrationLensDomainResult'),'Pass');assert(!(await page.isDisabled('#calibrationActivate')));
    await page.click('#calibrationRestorePreview');await page.waitForFunction(source=>document.querySelector('#calibrationPreviewSideLabel').textContent.includes(source.replaceAll('_',' ')),originalSource);
    await page.evaluate(()=>{localStorage.removeItem('nuvo-calibration-session');});calSession=null;await page.reload();await page.goto(url+'#calibration');await page.waitForFunction(()=>document.querySelector('#calibrationCanvas').closest('.sample-canvas').classList.contains('live'));
    checks.push('guided raw_stereo calibration overlay + 4+4 corner rectangles + steadiness auto-capture','auto-pause when targets met + Space manual capture + rejection reason log','actionable solve error banner + retry + lens domain audit row');
    await page.click('#calibrationPause');const calibrationBefore=requests.encoded;await page.waitForTimeout(800);assert.equal(requests.encoded,calibrationBefore);assert(await page.isVisible('#calibrationCanvas'));
    await page.click('#calibrationPause');await page.waitForFunction(()=>document.querySelector('#calibrationCanvas').closest('.sample-canvas').classList.contains('live'));
    await page.click('nav [data-page="system"]');const leftCalibration=requests.encoded;await page.waitForTimeout(800);assert.equal(requests.encoded,leftCalibration);
    checks.push('calibration preview permanently sized before session','calibration pause and leaving Calibrate release preview demand');
    await page.setViewportSize({width:390,height:844});
    for(const [hash,canvas,last] of [['calibrate','#calibrationCanvas','.calibration-method'],['monitor','#encodedCanvas','#applyBar']]){
      await page.goto(url+'#'+hash);await page.locator(canvas).scrollIntoViewIfNeeded();await page.waitForFunction(()=>encodedPreviewPage());
      if(hash==='calibrate')await page.evaluate(()=>document.querySelectorAll('#calibrate details').forEach(details=>details.open=true));
      await page.locator(last).scrollIntoViewIfNeeded();await page.evaluate(()=>window.scrollTo(0,document.body.scrollHeight));await page.waitForFunction(()=>!encodedPreviewPage());const offscreenRequests=requests.encoded;await page.waitForTimeout(800);assert.equal(requests.encoded,offscreenRequests,`${hash} releases demand when its preview scrolls offscreen`);
      await page.locator(canvas).scrollIntoViewIfNeeded();await page.waitForFunction(selector=>document.querySelector(selector).closest('.sample-canvas').classList.contains('live'),canvas);
    }
    await page.setViewportSize({width:1440,height:1050});checks.push('mobile offscreen previews release demand; scrolling back resumes');

    encoding.mode='raw';await page.goto(url+'#monitor');await page.evaluate(()=>refreshEncoding());assert(await page.isVisible('#encodedCanvas'));assert.match(await page.textContent('#encodedEmptyState'),/paused globally/);
    encoding.mode='both';await page.evaluate(()=>refreshEncoding());await page.waitForFunction(()=>document.querySelector('#viewerReceiving').textContent.includes('JPEG picture'));
    const sourceWrites=requests.configurationWrites.length;await page.selectOption('#previewSource','depth');await page.locator('#previewSourceApply').focus();await page.evaluate(()=>refreshEncoding());assert.equal(await page.inputValue('#previewSource'),'depth','polling preserves an unfocused source draft');assert.match(await page.textContent('#previewSourceState'),/not applied/);assert.equal(requests.configurationWrites.length,sourceWrites,'source draft never reconfigures encoder');encodingPostDelay=1200;await page.click('#previewSourceApply');assert(await page.isDisabled('#previewSource'));assert(await page.isDisabled('#previewSourceReset'));await page.evaluate(()=>refreshEncoding());assert(await page.isDisabled('#previewSourceApply'),'polling cannot unlock a pending source write');await page.waitForFunction(()=>!previewSourceBusy);encodingPostDelay=0;await page.locator('#encodedCanvas').scrollIntoViewIfNeeded();await page.waitForFunction(()=>document.querySelector('#encodedFormat').textContent.includes('depth visualization'));assert.match(await page.textContent('#previewSourceState'),/all encoded clients/);
    await page.waitForFunction(()=>!document.querySelector('#viewColorbar').hidden);
    assert.deepEqual(await page.locator('#viewColorbarTicks li').allTextContents(),['0.5','1','2','4','8','12'],'declared depth mapping labels the scale in metres');
    assert(await page.isVisible('#viewColorbarInvalid'));assert.match(await page.textContent('#viewCaption'),/not a measurement/);
    assert.equal(await page.locator('[data-view-source="depth"]').getAttribute('aria-pressed'),'true');
    await page.check('#rowGuides');assert(await page.isVisible('#rowGuideOverlay'));await page.uncheck('#rowGuides');
    checks.push('globally paused encoder keeps preview rectangle','shared source changes require explicit Apply and label actual visualization','source controls stay locked during save and refresh','depth preview is colour-mapped with a metric scale and invalid key','row guides toggle locally');
    externalDemandRate=7;await page.evaluate(()=>refreshHealth());const viewWrites=requests.configurationWrites.length;
    await page.click('[data-view-source="left_color"]');assert(await page.isVisible('#viewSwitchConfirm'),'switching a watched shared source asks first');assert.equal(requests.configurationWrites.length,viewWrites);
    await page.click('#viewSwitchCancel');assert(!(await page.isVisible('#viewSwitchConfirm')));assert.equal(requests.configurationWrites.length,viewWrites);
    await page.click('[data-view-source="left_color"]');await page.click('#viewSwitchAccept');await page.waitForFunction(()=>document.querySelector('[data-view-source="left_color"]').getAttribute('aria-pressed')==='true');
    assert.equal(encoding.source,'left_color');assert.equal(requests.configurationWrites.length,viewWrites+1);
    externalDemand=false;externalDemandRate=2;checks.push('view buttons confirm before changing a watched shared source');
    assert.deepEqual(rawAttempts,[]);assert.deepEqual(requests.raw,[]);

    await page.waitForFunction(()=>!document.querySelector('#manualExposure').disabled);
    const exposureBefore=await page.inputValue('#manualExposure');
    await page.fill('#manualExposure',String(Number(exposureBefore)===4000?4050:4000));
    assert(await page.locator('#manualExposure').evaluate(input=>input.closest('label').classList.contains('dirty')),'changed rows are marked');
    assert.match(await page.textContent('#applyPending'),/1 change · Capture 1/);assert(!(await page.isDisabled('#applyAll')));
    await page.click('#applyDiscard');assert.equal(await page.inputValue('#manualExposure'),exposureBefore);
    assert.equal(await page.textContent('#applyPending'),'No pending changes');assert(await page.isDisabled('#applyAll'));
    checks.push('one apply bar tracks rail changes and discards them');

    await page.click('nav [data-page="monitor"]');await page.locator('nav [data-page="monitor"]').focus();
    await page.keyboard.press('Tab');assert.equal(await page.evaluate(()=>document.activeElement.dataset.page),'calibrate');
    await page.keyboard.press('Enter');assert.equal(await active(),'calibrate');
    await page.locator('.skip-link').focus();await page.keyboard.press('Enter');assert.equal(await page.evaluate(()=>document.activeElement.id),'consoleMain');
    checks.push('keyboard navigation and skip link');

    for(const width of [320,390])for(const theme of ['light','dark']){
      await page.setViewportSize({width,height:844});await page.evaluate(theme=>applyTheme(theme,false),theme);
      for(const destination of ['monitor','calibrate','outputs','system']){
        await page.click(`nav [data-page="${destination}"]`);
        await page.waitForFunction(()=>window.scrollY<=1);
        assert(await page.locator('nav [data-page]').evaluateAll(items=>items.every(item=>{const r=item.getBoundingClientRect();return r.height>=44&&r.width>=44&&r.left>=0&&r.right<=innerWidth+1})),`all four mobile destinations must remain reachable at ${width}px`);
        const overflow=await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+2?[]:[...document.querySelectorAll('body *')].filter(e=>{const r=e.getBoundingClientRect();return r.width&&r.right>innerWidth+2;}).slice(0,6).map(e=>`${e.tagName.toLowerCase()}#${e.id}.${e.className}`));
        assert.deepEqual(overflow,[],`${destination} must fit ${width}px in ${theme}`);
        await page.screenshot({path:path.join(out,`${destination}-${width}-${theme}.png`),fullPage:false});
        if(destination==='outputs')await page.locator('#outputApplicationDelivery').screenshot({path:path.join(out,`delivery-paths-${width}-${theme}.png`)});
      }
    }
    for(const width of [320,390]){
      await page.setViewportSize({width,height:844});
      for(const legacy of ['exposure','streaming']){
        await page.goto(url+'#'+legacy);
        await page.waitForFunction(id=>{const section=document.querySelector('#'+id).getBoundingClientRect(),header=document.querySelector('header').getBoundingClientRect();return section.top>=header.bottom-1&&section.top<innerHeight;},legacy);
      }
    }
    checks.push('320px and 390px four-page layouts in both themes','legacy sections remain below the sticky header at narrow widths');

    await page.setViewportSize({width:1440,height:1050});
    await page.setViewportSize({width:960,height:900});await page.goto(url+'#monitor');
    assert(await page.evaluate(()=>{const view=document.querySelector('#viewerPicture').getBoundingClientRect(),rail=document.querySelector('#inspector').getBoundingClientRect();return rail.left>=view.right-1&&rail.top<=view.top+1&&document.documentElement.scrollWidth<=innerWidth+2;}),'settings rail stays beside the picture at 960 px');
    await page.screenshot({path:path.join(out,'monitor-960.png')});
    await page.setViewportSize({width:1440,height:1050});
    fixturePaths.ethernet.state='disconnected';fixturePaths.ethernet.interfaces[0].carrier=false;await page.goto(url+'#outputs');await page.reload();
    await page.waitForFunction(()=>document.querySelector('[name="outputPath"][value="wifi"]').checked);
    assert(!(await page.isDisabled('#outputApply')),'Outputs opens on a ready path, not a dead one');assert.equal(await page.textContent('#outputWarning'),'');
    fixturePaths=defaultPaths();checks.push('settings rail beside the picture at 960 px','Outputs defaults to the first ready path');
    pending=true;await page.goto(url+'#monitor');await page.reload();await page.waitForFunction(()=>document.querySelector('#setupState').textContent.includes('Calibration needed'));assert(await page.isVisible('#setupStrip'));assert(await page.isVisible('#setupState'));
    await page.waitForFunction(()=>document.querySelector('#connection').textContent==='Capture down');
    readinessOverride={state:'calibration_accepted',label:'Calibration accepted',message:'Matching per-unit declared validation; camera disconnected.',next_action:'Inspect camera/service health and verify fresh output.',accepted:true};
    await page.reload();await page.waitForFunction(()=>document.querySelector('#calibrationState').textContent==='Calibration accepted');
    assert.equal(await page.textContent('#connection'),'Capture down','accepted calibration does not hide an unavailable camera');
    readinessOverride={state:'unavailable',label:'Status unavailable/error',message:'Calibration belongs to another device.',next_action:'Import the original compatible bundle.',accepted:false};
    await page.reload();await page.waitForFunction(()=>document.querySelector('#calibrationState').textContent==='Status unavailable/error');
    await page.goto(url+'#calibration');assert.match(await page.textContent('#calibrationReadinessMessage'),/another device/);assert.match(await page.textContent('#calibrationReadinessAction'),/original compatible bundle/);
    assert.equal(await page.locator('details.calibration-board').getAttribute('open'),null);
    assert.equal(await page.locator('#calibrationSensorMode').evaluate(el=>el.checkValidity()),true,'calibrationSensorMode pattern is valid under HTML5 /v regex mode');
    assert.deepEqual(faviconRequests,[],'inline SVG favicon prevents /favicon.ico 404 requests');
    assert.deepEqual(consoleIssues,[],'no HTML pattern regex or favicon console errors');
    checks.push('pending calibration','accepted calibration with unavailable camera','specific readiness recovery','board and threshold fields collapsed','inline favicon and valid /v sensor-mode pattern');
    assert.deepEqual(errors,[]);fs.writeFileSync(path.join(out,'results.json'),JSON.stringify({fixture:true,network_policy:'synthetic path inventory for UI only; real gateway/Pi suites cover discovery and admission',checks,pageErrors:errors},null,2));
    console.log(`Browser unified-console and first-use journeys: ${checks.length} fixture checks passed; no page errors.`);
  }catch(error){
    await page?.screenshot({path:path.join(out,'failure.png'),fullPage:true}).catch(()=>{});
    fs.writeFileSync(path.join(out,'failure.json'),JSON.stringify({error:String(error).slice(0,4000),pageErrors:errors},null,2));throw error;
  }finally{
    await context?.tracing.stop({path:path.join(out,'trace.zip')}).catch(()=>{});
    await browser.close();await new Promise(resolve=>server.close(resolve));
  }
})().catch(error=>{console.error(error);server.close();process.exitCode=1;});

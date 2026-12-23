const assert=require('node:assert/strict');
const codec=require('../web/frame-codec.js');
function encoded(flags=1,overrides={},reserved=0){
  const metadata={schema_version:1,capture_epoch:1,capture_sequence:2,capture_time_ns:1000,source:'left_mono',codec:'jpeg',mime_type:'image/jpeg',width:728,height:544,keyframe:true,...overrides};
  const json=Buffer.from(JSON.stringify(metadata)),bytes=Buffer.alloc(32+json.length+1);
  bytes.write('NVE1');bytes.writeUInt16BE(1,4);bytes.writeUInt16BE(flags,6);bytes.writeUInt32BE(json.length,8);bytes.writeBigUInt64BE(1n,12);bytes.writeBigUInt64BE(1n,20);bytes.writeUInt32BE(reserved,28);json.copy(bytes,32);
  return bytes.buffer.slice(bytes.byteOffset,bytes.byteOffset+bytes.byteLength);
}
assert.equal(codec.parseEncoded(encoded()).metadata.codec,'jpeg');
for(const input of [encoded(0),encoded(3),encoded(1,{},1),encoded(1,{width:0}),encoded(1,{height:1081}),encoded(1,{codec:'other'}),encoded(1,{keyframe:'true'})])assert.throws(()=>codec.parseEncoded(input));
const invalidUtf8=encoded();new Uint8Array(invalidUtf8)[33]=255;assert.throws(()=>codec.parseEncoded(invalidUtf8));
for(const field of ['schema_version','capture_epoch','capture_sequence','capture_time_ns','source','codec','mime_type','width','height','keyframe'])assert.throws(()=>codec.parseEncoded(encoded(1,{[field]:undefined})));
let contexts=0,resizes=0,width=0,height=0,lastContextOptions=null;
const canvas={style:{},getContext:(_type,options)=>{contexts++;lastContextOptions=options;return {}},get width(){return width},set width(value){width=value;resizes++},get height(){return height},set height(value){height=value;resizes++}};
codec.prepareCanvas(canvas,728,544);codec.prepareCanvas(canvas,728,544);assert.equal(contexts,1);assert.equal(resizes,2,'steady preview frames reuse the canvas backing store');
assert.equal(lastContextOptions?.willReadFrequently,false,'visible preview canvas stays GPU-accelerated by default');
codec.prepareCanvas(canvas,640,480);assert.equal(resizes,4);assert.equal(contexts,1);
assert.equal(codec.parseFrame,undefined);assert.equal(codec.inspectDepth,undefined);
// Preview value mapping: only a declared mapping reserves code 0 for invalid pixels.
assert.equal(codec.previewValueMapping({source:'left_color'}),null,'camera pictures have no value mapping');
assert.deepEqual(codec.previewValueMapping({source:'depth'}),{declared:false,unit:'m'},'older runtimes do not declare invalid pixels');
const depthMapping=codec.previewValueMapping({source:'depth',value_mapping:'invalid0_linear8_255',value_unit:'m',value_at_min_code:12.2,value_at_max_code:0.2});
assert.deepEqual(depthMapping,{declared:true,unit:'m',low:12.2,high:0.2});
assert.deepEqual(codec.previewValueMapping({source:'disparity',value_mapping:'invalid0_linear8_255',value_unit:'px',value_at_min_code:0,value_at_max_code:0}),{declared:false,unit:'px'},'a degenerate range is not trusted');
assert.equal(codec.codePosition(0,true),-1);assert.equal(codec.codePosition(3,true),-1,'compression noise near zero stays invalid');
assert.equal(codec.codePosition(8,true),0);assert.equal(codec.codePosition(255,true),1);assert.equal(codec.codePosition(0,false),0,'undeclared code 0 is a value, not invalid');
assert(Math.abs(codec.valueFraction(0.2,depthMapping)-1)<1e-9&&Math.abs(codec.valueFraction(12.2,depthMapping))<1e-9);
assert.equal(codec.valueFraction(1,{declared:false}),null);
const pixels={width:2,height:1,data:new Uint8ClampedArray([0,0,0,255,255,255,255,255])};
codec.colourise(pixels,'viridis',depthMapping);
assert(pixels.data[0]<50&&pixels.data[0]===pixels.data[1]-2,'invalid pixel is drawn as neutral hatch');
const top=codec.colourLut('viridis');assert.deepEqual([...pixels.data.slice(4,7)],[...top.slice(765,768)],'maximum code uses the top of the colour map');
assert.equal(top.length,768,'exported colourLut keeps 768-byte RGB Uint8ClampedArray contract');
assert.deepEqual([...codec.colourLut('grey').slice(384,387)],[128,128,128]);
let scratchOpts=null,putPixels=null;
const scratch=codec.colouriseSource({},2,1,'inferno',depthMapping,()=>({width:0,height:0,getContext:(_t,o)=>{scratchOpts=o;return {drawImage(){},getImageData:()=>({width:2,height:1,data:new Uint8ClampedArray([2,2,2,255,255,255,255,255])}),putImageData:img=>{putPixels=img.data;}}}}));
assert(scratch&&scratchOpts?.willReadFrequently===true&&putPixels[4]===codec.colourLut('inferno')[765],'offscreen depth scratch uses willReadFrequently');
console.log('Browser compressed frame schema/bounds and reusable canvas checks passed');

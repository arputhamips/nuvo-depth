/* Bounded compressed-preview parsing and reusable canvas context. */
(function(root,factory){const codec=factory();if(typeof module==='object'&&module.exports)module.exports=codec;else root.NuvoFrameCodec=codec;})(globalThis,function(){
'use strict';
function parseMetadata(buffer,offset,length){
  const metadata=JSON.parse(new TextDecoder('utf-8',{fatal:true}).decode(new Uint8Array(buffer,offset,length)));
  if(!metadata||Array.isArray(metadata)||metadata.schema_version!==1)throw new Error('Invalid frame metadata schema');
  return metadata;
}
function parseEncoded(buffer) {
  const view=new DataView(buffer);
  if(buffer.byteLength<32||String.fromCharCode(...new Uint8Array(buffer,0,4))!=='NVE1'||view.getUint16(4,false)!==1||view.getUint16(6,false)&~1||view.getUint32(28,false)!==0)throw new Error('Invalid encoded frame');
  const metadataLength=view.getUint32(8,false),payloadLength=Number(view.getBigUint64(12,false));
  const streamSequence=Number(view.getBigUint64(20,false));
  if(!metadataLength||metadataLength>65536||!payloadLength||payloadLength>33554432||!Number.isSafeInteger(streamSequence)||streamSequence<=0||32+metadataLength+payloadLength!==buffer.byteLength)throw new Error('Encoded frame bounds rejected');
  const metadata=parseMetadata(buffer,32,metadataLength);
  for(const name of ['capture_epoch','capture_sequence','capture_time_ns','source','codec','mime_type','width','height','keyframe'])if(!(name in metadata))throw new Error('Incomplete encoded metadata');
  if(typeof metadata.keyframe!=='boolean'||!!(view.getUint16(6,false)&1)!==metadata.keyframe)throw new Error('Encoded keyframe metadata disagrees with header');
  if(!['jpeg','h264'].includes(metadata.codec)||!Number.isSafeInteger(metadata.width)||!Number.isSafeInteger(metadata.height)||metadata.width<=0||metadata.height<=0||metadata.width>1920||metadata.height>1080)throw new Error('Invalid encoded dimensions or codec');
  return {metadata,streamSequence,payload:new Uint8Array(buffer,32+metadataLength,payloadLength)};
}
const canvasStates = new WeakMap();
function prepareCanvas(canvas, width, height, options) {
  let state=canvasStates.get(canvas);
  if(!state){
    state={context:canvas.getContext('2d',{willReadFrequently:Boolean(options?.willReadFrequently)})};
    canvasStates.set(canvas,state);
  }
  if(canvas.width!==width)canvas.width=width;
  if(canvas.height!==height)canvas.height=height;
  canvas.style.aspectRatio=`${width} / ${height}`;
  return state;
}
// Depth and disparity previews carry 8-bit codes. Runtimes that declare
// value_mapping reserve code 0 for invalid pixels and map 8..255 linearly.
const VALUE_MAPPING='invalid0_linear8_255',MIN_CODE=8,MAX_CODE=255,INVALID_BELOW=4;
function previewValueMapping(metadata){
  if(!metadata||!['depth','disparity'].includes(metadata.source))return null;
  if(metadata.value_mapping!==VALUE_MAPPING)return {declared:false,unit:metadata.source==='depth'?'m':'px'};
  const low=Number(metadata.value_at_min_code),high=Number(metadata.value_at_max_code);
  if(!Number.isFinite(low)||!Number.isFinite(high)||low===high)return {declared:false,unit:metadata.source==='depth'?'m':'px'};
  return {declared:true,unit:metadata.value_unit==='m'?'m':'px',low,high};
}
// Polynomial fits of matplotlib's viridis and inferno (perceptually uniform).
const COLOUR_FITS={
  viridis:[[0.2777273272234177,0.005407344544966578,0.3340998053353061],[0.1050930431085774,1.404613529898575,1.384590162594685],[-0.3308618287255563,0.214847559468213,0.09509516302823659],[-4.634230498983486,-5.799100973351585,-19.33244095627987],[6.228269936347081,14.17993336680509,56.69055260068105],[4.776384997670288,-13.74514537774601,-65.35303263337234],[-5.435455855934631,4.645852612178535,26.3124352495832]],
  inferno:[[0.0002189403691192265,0.001651004631001012,-0.01948089843709184],[0.1065134194856116,0.5639564367884091,3.932712388889277],[11.60249308247187,-3.972853965665698,-15.9423941062914],[-41.70399613139459,17.43639888205313,44.35414519872813],[77.162935699427,-33.40235894210092,-81.80730925738993],[-71.31942824499214,32.62606426397723,73.20951985803202],[25.13112622477341,-12.24266895238567,-23.07032500287172]]
};
const lutCache=new Map();
function colourLut(name){
  const key=COLOUR_FITS[name]?name:'grey';
  if(lutCache.has(key))return lutCache.get(key);
  const lut=new Uint8ClampedArray(256*3);
  for(let index=0;index<256;index++){
    const t=index/255;
    for(let channel=0;channel<3;channel++){
      if(key==='grey'){lut[index*3+channel]=index;continue;}
      const c=COLOUR_FITS[key];let value=c[6][channel];
      for(let order=5;order>=0;order--)value=c[order][channel]+t*value;
      lut[index*3+channel]=Math.round(255*Math.min(1,Math.max(0,value)));
    }
  }
  lutCache.set(key,lut);return lut;
}
// Position on the colour ramp (0 = minimum valid code, 1 = maximum) or -1 for invalid.
function codePosition(code,declared){
  if(!declared)return code/255;
  if(code<INVALID_BELOW)return -1;
  return Math.min(1,Math.max(0,(code-MIN_CODE)/(MAX_CODE-MIN_CODE)));
}
const LITTLE_ENDIAN=(()=>{const b=new ArrayBuffer(4);new Uint8Array(b)[0]=1;return new Uint32Array(b)[0]===1;})();
const ALPHA_MASK=LITTLE_ENDIAN?0xFF000000:0x000000FF;
function packRgb24(r,g,b){return LITTLE_ENDIAN?((b<<16)|(g<<8)|r):(((r<<24)|(g<<16)|(b<<8))>>>0);}
const HATCH_RGB32=[packRgb24(23,25,29),packRgb24(38,40,44)];
const lut32Cache=new Map();
function colourCodeLut32(name,declared){
  const key=`${COLOUR_FITS[name]?name:'grey'}:${declared?1:0}`;
  if(lut32Cache.has(key))return lut32Cache.get(key);
  const lut=colourLut(name),table=new Uint32Array(256);
  for(let code=0;code<256;code++){
    const position=codePosition(code,declared);
    if(position<0)continue;
    const entry=Math.round(position*255)*3;
    table[code]=packRgb24(lut[entry],lut[entry+1],lut[entry+2]);
  }
  lut32Cache.set(key,table);return table;
}
function colourise(image,name,mapping){
  const data=image.data,width=image.width,declared=!!mapping?.declared;
  if((data.byteOffset&3)===0&&(data.byteLength&3)===0&&width>0){
    const table=colourCodeLut32(name,declared);
    const pixels32=new Uint32Array(data.buffer,data.byteOffset,data.byteLength>>>2);
    const total=pixels32.length;
    if(!declared){
      for(let i=0;i<total;i++){
        pixels32[i]=(pixels32[i]&ALPHA_MASK)|table[data[i<<2]];
      }
      return image;
    }
    let x=0,y=0;
    for(let i=0;i<total;i++){
      const code=data[i<<2];
      if(code<INVALID_BELOW){
        pixels32[i]=(pixels32[i]&ALPHA_MASK)|HATCH_RGB32[((x+y)>>2)&1];
      }else{
        pixels32[i]=(pixels32[i]&ALPHA_MASK)|table[code];
      }
      if(++x===width){x=0;++y;}
    }
    return image;
  }
  const lut=colourLut(name);
  for(let pixel=0,offset=0;offset<data.length;pixel++,offset+=4){
    const position=codePosition(data[offset],declared);
    if(position<0){
      const x=pixel%width,y=(pixel-x)/width,shade=((x+y)>>2)&1?38:23;
      data[offset]=shade;data[offset+1]=shade+2;data[offset+2]=shade+6;continue;
    }
    const entry=Math.round(position*255)*3;
    data[offset]=lut[entry];data[offset+1]=lut[entry+1];data[offset+2]=lut[entry+2];
  }
  return image;
}
let depthScratchCanvas=null,depthScratchContext=null;
function colouriseSource(source,width,height,name,mapping,createScratch){
  if(!depthScratchCanvas){
    const factory=createScratch||(typeof OffscreenCanvas==='function'?(w,h)=>new OffscreenCanvas(w,h):
      (typeof document==='object'&&document?.createElement?()=>document.createElement('canvas'):null));
    if(!factory)return null;
    depthScratchCanvas=factory(width,height);
    depthScratchContext=depthScratchCanvas?.getContext?.('2d',{willReadFrequently:true})||null;
    if(!depthScratchContext)return null;
  }
  if(depthScratchCanvas.width!==width)depthScratchCanvas.width=width;
  if(depthScratchCanvas.height!==height)depthScratchCanvas.height=height;
  depthScratchContext.drawImage(source,0,0);
  if(!depthScratchContext.getImageData||!depthScratchContext.putImageData)return null;
  const image=depthScratchContext.getImageData(0,0,width,height);
  depthScratchContext.putImageData(colourise(image,name,mapping),0,0);
  return depthScratchCanvas;
}
// Fraction from the bottom of the scale bar for a measurement value.
function valueFraction(value,mapping){
  if(!mapping?.declared)return null;
  return (value-mapping.low)/(mapping.high-mapping.low);
}
return Object.freeze({parseEncoded,prepareCanvas,previewValueMapping,colourLut,codePosition,colourise,colouriseSource,valueFraction});
});

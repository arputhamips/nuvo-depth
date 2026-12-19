const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const source = fs.readFileSync(path.join(__dirname, '../web/app.js'), 'utf8');
const start = source.indexOf('function calibrationCoverageCells(');
const end = source.indexOf('function renderCalibration(', start);
assert(start >= 0 && end > start);
const context = vm.createContext({});
vm.runInContext(source.slice(start, end), context);
const cells = status => Array.from(context.calibrationCoverageCells(status)).sort();
assert.deepEqual(cells({coverage:{occupied_cell_indices:[0,1,2,3,4,5,6,7,8]},
  captures:[{accepted:false,common_corners:73}]}), [0,1,2,3,4,5,6,7,8],
  'a rejected newest capture must not erase prior field coverage');
assert.deepEqual(cells({captures:[
  {accepted:true,quality:{left:{center_x:.1,center_y:.1}}},
  {accepted:true,quality:{left:{center_x:.8,center_y:.8}}},
  {accepted:false,quality:{left:{center_x:.5,center_y:.5}}}
]}), [0,8], 'older device responses retain their full-history coverage fallback');
assert.deepEqual(cells({coverage:{occupied_cell_indices:[]},
  captures:[{accepted:true,quality:{left:{center_x:.5,center_y:.5}}}]}), [],
  'an explicit empty server grid is authoritative');
assert.deepEqual(cells({coverage:{occupied_cell_indices:[-1,0,8,9,1.5,'2',0]}}), [0,8]);
assert.deepEqual(cells({}), []);
console.log('Calibration status coverage contract OK');
const profileStart=source.indexOf('function calibrationProfileId(');
const profileEnd=source.indexOf('function calibrationConfiguration(',profileStart);
vm.runInContext(source.slice(profileStart,profileEnd),context);
assert.equal(context.calibrationProfileId({profile_id:'balanced_728x544_10'}),'balanced_728x544_10');
assert.throws(()=>context.calibrationProfileId({}),/active capture profile/);
assert.throws(()=>context.calibrationProfileId({profile_id:'../other'}),/active capture profile/);
const html=fs.readFileSync(path.join(__dirname,'../web/index.html'),'utf8');
assert.match(html, /id="calibrationPresetId"[^>]*readonly/);
assert.match(source,/preset_id:calibrationProfileId\(lastHealth\)/);
// Guided calibration helpers: 4+4 outer-corner boxes, steadiness motion, hints, retryable solve.
const plain = value => JSON.parse(JSON.stringify(value));
assert.deepEqual(plain(context.calibrationCornerSpec({})), {width_fraction:0.18,height_fraction:0.19,target_corners:8});
assert.deepEqual(plain(context.calibrationCornerSpec({coverage:{corner_box:{width_fraction:0.2,height_fraction:0.22,target_corners:10}}})),
  {width_fraction:0.2,height_fraction:0.22,target_corners:10});
const partial={state:'collecting',accepted_pairs:10,required_pairs:30,coverage:{score:0.4,occupied_cell_indices:[4],size_bands:['mid'],corner_counts_left:[8,2,8,8],corner_counts_right:[8,4,8,8],corner_box:{width_fraction:0.18,height_fraction:0.19,target_corners:8}}};
assert.deepEqual(plain(context.calibrationCornerCounts(partial)),{left:[8,2,8,8],right:[8,4,8,8],target:8,met:6});
assert.equal(context.calibrationTargetsMet(partial,0.65),false);
assert.equal(context.calibrationCanSolve(partial,0.65),false);
assert.match(context.calibrationNextPoseHint(partial,0.65).text,/top-right \(TR\).*L 2\/8.*R 4\/8/);
const allCorners={state:'failed',accepted_pairs:30,required_pairs:30,coverage:{score:0.8,occupied_cell_indices:[0,1,2,3,4,5,6,7,8],size_bands:['mid','far'],corner_counts_left:[8,9,8,10],corner_counts_right:[9,8,8,8]}};
assert.equal(context.calibrationCanSolve(allCorners,0.65),true,'Solve remains retryable from failed state when counts qualify');
assert.match(context.calibrationNextPoseHint(allCorners,0.65).text,/move closer for a near pose/);
const complete={...allCorners,state:'ready',coverage:{...allCorners.coverage,size_bands:['near','mid','far']}};
assert.equal(context.calibrationTargetsMet(complete,0.65),true);
assert.equal(context.calibrationNextPoseHint(complete,0.65).ready,true);
const frameA={capture_sequence:10,left_corners:[[0,100,100],[1,200,100],[2,100,200]],right_corners:[[0,90,100],[1,190,100]]};
const frameB={capture_sequence:11,left_corners:[[0,100.5,100],[1,200.5,100],[2,100.5,200]],right_corners:[[0,90.5,100],[1,190.5,100]]};
const frameMoved={capture_sequence:12,left_corners:[[0,105,100],[1,205,100],[2,105,200]],right_corners:[[0,95,100],[1,195,100]]};
assert.equal(context.calibrationCornerMotionPx(frameA,frameA),null,'identical sequence does not fake zero motion');
assert(Math.abs(context.calibrationCornerMotionPx(frameA,frameB)-0.5)<1e-6);
assert(context.calibrationCornerMotionPx(frameB,frameMoved)>4.0);
assert.equal(context.calibrationConvexHull([[0,0],[10,0],[10,10],[0,10],[5,5]]).length,4);
console.log('Guided calibration overlay and auto-capture helper contract OK');

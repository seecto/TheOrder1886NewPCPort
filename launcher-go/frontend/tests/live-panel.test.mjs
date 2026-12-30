import test from 'node:test';
import assert from 'node:assert/strict';
import {applyBadge,gpuRows,statusLine,liveSection} from '../.test-build/live-panel.js';
const same=value=>value;

test('every game setting says when it takes effect',()=>{
 assert.match(applyBadge('now',same,same),/Applies now/);
 assert.match(applyBadge('restart',same,same),/Needs restart/);
 assert.equal(applyBadge('launcher',same,same),'');
});

test('an unreported value is a dash, not zero',()=>{
 const reading={load:45,memory_used:8192,memory_total:16384,clock:2730,power:null,temperature:61};
 const rows=Object.fromEntries(gpuRows(reading));
 assert.equal(rows['Video memory'],'8.0 / 16.0 GiB');
 assert.equal(rows.Power,'—');
 assert.match(statusLine(reading,{running:true,frames:{fps:59.6,worst_ms:21},reason:''}),/^59\.6 FPS/);
 assert.doesNotMatch(statusLine(reading,null),/FPS/);
 assert.match(liveSection(null,null,'nvidia-smi is not available',same,same),/role="alert"/);
});

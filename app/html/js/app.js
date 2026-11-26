/*
 * Port Testing page: only what this app adds to the UI kit (kit/acap-kit.js).
 * Endpoints: match, check, cameras, test, setup, results (main.c); resources, processes, apps, log and
 * configio come from the kit.
 */
(function () {
'use strict';
const { $, $$, esc } = Kit;

const clone = o => JSON.parse(JSON.stringify(o));
const two = n => String(n).padStart(2, '0');
const clock = t => { const d = new Date(t * 1000); return two(d.getHours()) + ':' + two(d.getMinutes()) + ':' + two(d.getSeconds()); };
const mmss = s => Math.floor(s / 60) + ':' + two(Math.floor(s % 60));
const ms = v => v == null || v < 0 ? '–' : (v < 10 ? v.toFixed(1) : Math.round(v)) + ' ms';
/* The same limits as the camera side (pt.h CLOCK_LIMIT_S, CLOCK_WARN_S) */
const CLOCK_LIMIT_MIN = 2, CLOCK_WARN_S = 60;
const gapWords = s => { s = Math.round(Math.abs(s)); return s < 60 ? s + ' s' : s < 3600 ? Math.floor(s / 60) + ' min' + (s % 60 ? ' ' + (s % 60) + ' s' : '') : Math.floor(s / 3600) + ' h ' + Math.floor(s % 3600 / 60) + ' min'; };

let devices = [], savedDevices = [];   /* what the page shows, and what the camera has */
let codes = {};                         /* new pair codes typed since the last save, by id */
let setup = {};
let table, foot, foot2, log, copy;

/*==================================================== Devices */
const changed = d => { const s = savedDevices.find(x => x.id === d.id); return !s || s.name !== d.name || s.address !== d.address || s.enabled !== d.enabled || !!codes[d.id]; };
function markDirty() {
	const strip = l => JSON.stringify(l.map(d => ({ id: d.id, name: d.name, address: d.address, enabled: d.enabled })));
	foot.dirty(strip(devices) !== strip(savedDevices) || Object.keys(codes).length > 0);
	table.render(devices);
	fillOpponents();
}
function status(d) {
	if (!d.enabled) return { word: 'Disabled', tip: 'Switched off: no matches or hellos with it.' };
	if (changed(d)) return { word: 'Not saved', tip: 'Press Save to start using these changes.' };
	if (!d.pairSet) return { word: 'Waiting', extra: 'No pair code', tip: 'Type the same pair code here and on that device.' };
	const ago = d.seenAt ? Math.max(0, Math.round(Date.now() / 1000 - d.seenAt)) : null;
	const gap = d.clockGapS != null ? Math.abs(d.clockGapS) : null;
	const clockFix = ' Signed messages more than ' + CLOCK_LIMIT_MIN + ' minutes off the receiving device\'s clock are refused, so a recorded message can\'t be replayed. Keep the clocks within ' +
		CLOCK_LIMIT_MIN + ' minutes of each other (best within a few seconds): set both devices to the same NTP server in their Date and time settings.';
	if (d.state === 'Clocks apart' || (gap != null && gap > CLOCK_LIMIT_MIN * 60 && d.state !== 'Reachable' && d.state !== 'Busy'))
		return { word: 'Problem', extra: gap != null ? 'Clocks ' + gapWords(gap) + ' apart' : 'Clocks too far apart',
			tip: 'Its clock is ' + (gap != null ? gapWords(gap) + ' ' + (d.clockGapS > 0 ? 'ahead of' : 'behind') + ' this camera\'s' : 'too far from this camera\'s') + ', more than the ' + CLOCK_LIMIT_MIN + ' minutes allowed.' + clockFix };
	if ((d.state === 'Reachable' || d.state === 'Busy') && gap != null && gap >= CLOCK_WARN_S)
		return { word: 'Waiting', extra: 'Clocks ' + gapWords(gap) + ' apart', tip: 'It answers, but its clock is ' + gapWords(gap) + ' ' + (d.clockGapS > 0 ? 'ahead of' : 'behind') + ' this camera\'s, close to the ' + CLOCK_LIMIT_MIN + ' minutes allowed.' + clockFix };
	switch (d.state) {
		case 'Reachable': return { word: 'Listening', extra: ago != null ? 'answered ' + (ago < 60 ? ago + ' s' : Math.round(ago / 60) + ' min') + ' ago' : 'Reachable', tip: 'It answered a signed hello.' + (gap != null ? ' Clocks ' + gapWords(gap) + ' apart.' : '') };
		case 'Busy': return { word: 'Triggered', extra: 'Playing a match', tip: 'It is playing a match now.' };
		case 'Checking': return { word: 'Waiting', extra: 'Checking…', tip: 'A hello is on its way.' };
		case 'Wrong pair code': return { word: 'Problem', extra: 'Wrong pair code', tip: 'It answered, but its pair code is different. Type the same code on both devices.' };
		case 'Not listed there': return { word: 'Problem', extra: 'Not listed there', tip: 'That device doesn\'t list this camera, or lists it at another address. Add this camera on its Devices tab.' };
		case 'App not running': return { word: 'Problem', extra: 'App not running', tip: 'Nothing listens on the invite port there: Port Testing is not installed or not running, or the invite port differs.' };
		case 'Not allowed': return { word: 'Problem', extra: 'Outside the networks', tip: 'Its address is outside the allowed networks (Settings).' };
		case 'Name not found': return { word: 'Problem', extra: 'Name not found', tip: 'The name could not be looked up. Use an IP address, or check the camera\'s DNS.' };
		default: return { word: 'Problem', extra: d.state || 'Not answering', tip: 'No answer to the last hellos. Check that it is on, reachable, and that Port Testing runs there.' };
	}
}
function newCode() {
	const abc = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789', b = new Uint8Array(20);
	crypto.getRandomValues(b);
	let s = '';
	b.forEach((x, i) => { s += abc[x % abc.length]; if (i % 5 === 4 && i < 19) s += '-'; });
	return s;
}
function edit(d) {
	const isNew = !devices.includes(d);
	Kit.editor({
		title: isNew ? 'New device' : d.name, enabled: d.enabled,
		body: '<div class="form"><div class="section">Which device</div>' +
			'<div class="lbl"><label for="e-n">Name</label></div><input type="text" id="e-n" maxlength="64" placeholder="e.g. Gate camera">' +
			'<div class="lbl"><label for="e-a">Address</label></div><input type="text" id="e-a" maxlength="253" placeholder="192.0.2.10 or a name">' +
			'<div class="section">Pair code</div>' +
			'<div class="lbl"><label for="e-p">Pair code</label></div><div class="inline"><input type="text" id="e-p" maxlength="128" autocomplete="off" spellcheck="false" style="flex:1 1 200px;min-width:0"><button type="button" class="btn sm" id="e-g">Generate</button></div>' +
			'<div class="help">Type the same code on the other device, 16 characters or more, no spaces. Not shown again after saving.</div></div>',
		fill(root) {
			$('#e-n', root).value = d.name || '';
			$('#e-a', root).value = d.address || '';
			$('#e-p', root).value = codes[d.id] || '';
			$('#e-p', root).placeholder = d.pairSet ? 'Set. Type a new one to change it' : 'Generate one, or type the other device\'s';
			$('#e-g', root).onclick = () => { $('#e-p', root).value = newCode(); $('#e-p', root).select(); };
		},
		how: () => '<b>How this works:</b> this camera signs each invite with the pair code. The other device checks the signature and only then opens its game port, for this match and this camera only.',
		done(root, enabled) {
			const name = $('#e-n', root).value.trim(), address = $('#e-a', root).value.trim(), code = $('#e-p', root).value.trim();
			if (!name) { $('#e-n', root).focus(); Kit.toast('Give it a name.', 'info'); return false; }
			if (devices.some(x => x !== d && x.name.toLowerCase() === name.toLowerCase())) { $('#e-n', root).focus(); Kit.toast('Another device has that name.', 'info'); return false; }
			if (!/^[A-Za-z0-9.:-]{1,253}$/.test(address)) { $('#e-a', root).focus(); Kit.toast('Give an IP address or a name.', 'info'); return false; }
			if (code && !/^[\x21-\x7e]{16,128}$/.test(code)) { $('#e-p', root).focus(); Kit.toast('The pair code needs 16 to 128 characters, no spaces.', 'info'); return false; }
			if (isNew) { d.id = 'c' + Date.now().toString(36) + Math.random().toString(36).slice(2, 6); devices.push(d); }
			Object.assign(d, { name, address, enabled });
			if (code) codes[d.id] = code; else delete codes[d.id];
			markDirty();
		},
		test: isNew ? null : () => test(d),
		remove: isNew ? null : () => { devices = devices.filter(x => x !== d); delete codes[d.id]; markDirty(); }
	});
}
async function test(d) {
	if (changed(d)) { Kit.toast('Save first: the test uses the saved settings.', 'info'); return; }
	try { const r = await Kit.post('test', { id: d.id }); Kit.toast(d.name + ': ' + r.message, r.ok ? 'info' : 'bad'); loadDevices(); log.refresh(); }
	catch (e) { Kit.toast('Test failed: ' + e.message, 'bad'); }
}
async function loadDevices(keepEdits) {
	const r = await Kit.get('cameras');
	const live = r.cameras || [];
	if (keepEdits && foot.isDirty()) {
		/* keep what is being edited; refresh only the live states */
		devices.forEach(d => { const l = live.find(x => x.id === d.id); if (l) Object.assign(d, { state: l.state, rttMs: l.rttMs, seenAt: l.seenAt, pairSet: l.pairSet }); });
		savedDevices = live;
	} else {
		savedDevices = live;
		devices = clone(live);
	}
	markDirty();
}

/*==================================================== Play */
let curTab = 'check';
let game = 'pong', state = null, wireSeq = 0, matchId = null, polling = null;
let ball = { x: 5000, y: 5000, base: null }, paddles = { l: 5000, r: 5000, tl: 5000, tr: 5000 };

function fillOpponents() {
	const sel = $('#opp'), was = sel.value;
	const usable = savedDevices.filter(d => d.enabled && d.pairSet);
	sel.innerHTML = usable.length ? usable.map(d => '<option value="' + esc(d.name) + '">' + esc(d.name) + ' · ' + esc(d.address) + '</option>').join('')
		: '<option value="">No device with a pair code yet: add one on the Devices tab</option>';
	if (usable.some(d => d.name === was)) sel.value = was;
	$('#known').innerHTML = savedDevices.map(d => '<option value="' + esc(d.address) + '">' + esc(d.name) + '</option>').join('');
	drawControls();
}
function fillMinutes() {
	const longest = setup.longestMinutes || 15, usual = setup.defaultMinutes || 5;
	const opts = [];
	for (let m = 1; m <= longest; m++) opts.push('<option value="' + m + '">' + m + ' min</option>');
	const sel = $('#minutes'), was = +sel.value;
	sel.innerHTML = opts.join('');
	sel.value = String(was && was <= longest ? was : usual);
}
function setGame(g) {
	game = g;
	$$('#game button').forEach(b => b.classList.toggle('on', b.dataset.g === g));
	$('#speedF').hidden = g !== 'battleship';
	if (!state || !state.game) { $('#pongView').hidden = g !== 'pong'; $('#bsView').hidden = g === 'pong'; }
}
function drawControls() {
	const playing = !!(state && state.playing);
	$('#start').disabled = playing || !$('#opp').value;
	$('#stop').disabled = !playing;
	['#opp', '#minutes', '#speed', '#encrypt'].forEach(s => { $(s).disabled = playing; });
	$$('#game button').forEach(b => { b.disabled = playing; });
}
async function start() {
	$('#start').disabled = true;
	try {
		await Kit.post('match', { action: 'start', camera: $('#opp').value, game, minutes: +$('#minutes').value, speed: $('#speed').value, encrypt: $('#encrypt').checked });
		Kit.toast('Match started against ' + $('#opp').value + '.', 'info');
		poll();
	} catch (e) { Kit.toast('Could not start: ' + e.message, 'bad'); drawControls(); }
}
async function stop() {
	const ok = await Kit.ask({ title: 'Stop the match?', text: 'The match against ' + (state && state.camera) + ' ends now and is kept in Results.', ok: 'Stop match', logged: true });
	if (!ok) return;
	try { await Kit.post('match', { action: 'stop' }); Kit.toast('Stopping the match.', 'info'); }
	catch (e) { Kit.toast('Could not stop: ' + e.message, 'bad'); }
}

function grid(el) { el.innerHTML = Array.from({ length: 100 }, (_, i) => '<i data-c="' + 'ABCDEFGHIJ'[Math.floor(i / 10)] + (i % 10 + 1) + '"></i>').join(''); }

function newMatch(s) {
	matchId = s.id;
	wireSeq = 0;
	$('#wire').replaceChildren();
	grid($('#gA')); grid($('#gB'));
	$('#pongView').hidden = s.game !== 'pong';
	$('#bsView').hidden = s.game === 'pong';
	setGame(s.game);
}

function drawState(s) {
	state = s;
	const has = !!s.id;
	if (has && s.id !== matchId) newMatch(s);
	const pill = $('#playing');
	pill.className = 'pill ' + (s.playing ? 'on' : 'off');
	pill.textContent = s.playing ? 'Playing · ' + mmss(s.left) + ' left' : has ? 'Last match' : 'Not playing';
	drawControls();
	$('#ended').hidden = !s.ended;
	$('#ended').textContent = s.ended ? s.ended + (s.endedAt ? ' · ' + clock(s.endedAt) : '') : '';
	/* where it is played */
	const w = $('#where');
	w.hidden = !has;
	if (has) {
		const where = s.host ? 'this camera, port' : s.camera + ' (' + s.ip + '), port';
		w.innerHTML = 'Played on <b>' + esc(s.proto) + ' ' + esc(String(s.port)) + '</b> at ' + esc(where).replace(/, port$/, '') +
			(s.host ? ', for ' + esc(s.camera) + ' at <b>' + esc(s.ip) + '</b>' : '') + ' · ' + (s.encrypt ? 'encrypted' : 'not encrypted') +
			' · invites on TCP ' + esc(String(setup.controlPort || 5300));
	}
	if (!has) { drawFigs(null); return; }
	const thisName = 'This camera', other = s.camera;
	if (s.pong) {
		const p = s.pong;
		/* the host plays on the left */
		$('#nL').textContent = s.host ? thisName + ' · host' : other + ' · host';
		$('#nR').textContent = s.host ? other : thisName;
		$('#sL').textContent = p.scoreLeft; $('#sR').textContent = p.scoreRight;
		ball.base = { x: p.x, y: p.y, vx: s.playing ? p.vx || 0 : 0, vy: s.playing ? p.vy || 0 : 0, at: performance.now() - (p.ageMs || 0) };
		paddles.tl = p.left; paddles.tr = p.right;
		if (!s.playing) { ball.x = p.x; ball.y = p.y; paddles.l = p.left; paddles.r = p.right; }
	}
	if (s.battleship) {
		const b = s.battleship;
		$('#bB').textContent = other + '\'s fleet';
		$('#leftA').textContent = b.myLeft + ' cells left';
		$('#leftB').textContent = b.theirLeft + ' cells left';
		const fleet = new Set(b.fleet || []);
		$$('#gA i').forEach(i => {
			const c = i.dataset.c, r = (b.atMe || {})[c];
			i.className = (fleet.has(c) && !(r && r !== 'MISS') ? 'ship' : '') + (r ? r === 'MISS' ? ' miss' : ' hit' : '') + (b.lastAtMe === c ? ' last' : '');
		});
		$$('#gB i').forEach(i => {
			const c = i.dataset.c, r = (b.mine || {})[c];
			i.className = (r ? r === 'MISS' ? 'miss' : 'hit' : '') + (b.lastMine === c ? ' last' : '');
		});
		(b.wire || []).forEach(l => {
			if (l.seq <= wireSeq) return;
			wireSeq = l.seq;
			const d = document.createElement('div');
			d.innerHTML = '<span class="t">+' + l.t.toFixed(1) + ' s</span><span>' + esc(l.me ? thisName + ' → ' + other : other + ' → ' + thisName) + '</span><span>' + esc(l.text) + '</span><span class="n">' + l.bytes + ' B</span>';
			$('#wire').prepend(d);
		});
		while ($('#wire').children.length > 200) $('#wire').lastChild.remove();
	}
	drawFigs(s);
}

function drawFigs(s) {
	const f = [];
	if (!s) f.push(['Match', 'None yet'], ['Ports', 'Invites TCP ' + (setup.controlPort || 5300) + ', Battleship TCP ' + (setup.battleshipPort || 5301) + ', Pong UDP ' + (setup.pongPort || 5302)]);
	else if (s.pong) {
		const p = s.pong, secs = Math.max(1, s.elapsed);
		f.push(['Port', s.proto + ' ' + s.port],
			['Updates a second', '30 each way'],
			['Lost in the last 10 s', p.lost10s + (p.lost10s ? ' (the ball skipped)' : ''), p.lost10s > 0],
			['Round trip', ms(s.rttMs), s.trouble],
			['Each update', p.updateBytes + ' bytes' + (s.encrypt ? ' (sealed)' : '')],
			['From this camera', (p.bytesOut / secs / 1000).toFixed(1) + ' kB/s'],
			['Link trouble event', s.trouble ? 'On' : 'Off', s.trouble]);
	} else if (s.battleship) {
		const b = s.battleship;
		f.push(['Port', s.proto + ' ' + s.port],
			['Shot every', s.speed === 'slow' ? '2 s' : s.speed === 'fast' ? '0.3 s' : '1 s'],
			['Round trip (shot to answer)', ms(s.rttMs), s.trouble],
			['Bytes so far', String(b.bytes)],
			['Lines', String(b.wireSeq)],
			['Link trouble event', s.trouble ? 'On' : 'Off', s.trouble]);
	}
	$('#figs').innerHTML = f.map(x => '<div class="fig kit-tile"><span>' + esc(x[0]) + '</span><b class="' + (x[2] ? 'wrn' : '') + '">' + esc(x[1]) + '</b></div>').join('');
}

/* 10 readings a second while a match plays and the Play tab shows, else one every 2 s */
let pollBusy = false, pollAgain = false;
async function poll() {
	/* one reading at a time: a second loop (a tab change, the browser tab coming back) would let answers
	 * arrive out of order, and an older ball position drawn after a newer one looks like a bounce mid-court */
	if (pollBusy) { pollAgain = true; return; }
	pollBusy = true;
	clearTimeout(polling);
	let next = 2000;
	try {
		const s = await Kit.get('match?wire=' + wireSeq);
		if (s.id && s.id !== matchId) { wireSeq = 0; }
		drawState(s);
		if (s.playing && !document.hidden && curTab === 'play') next = 100;
		if (s.playing === false && state && state.id && polling && !s.playing && lastPlaying) { loadResults(); loadDevices(true); }
		lastPlaying = !!s.playing;
	} catch (e) { /* the kit's Live light shows a camera that stops answering */ }
	pollBusy = false;
	clearTimeout(polling);
	polling = setTimeout(poll, pollAgain ? 0 : next);
	pollAgain = false;
}
let lastPlaying = false;

/* Where the ball is now: from the last reading, its speed (court units per update, 30 updates a second)
 * and the reading's age; it bounces off the top and bottom, and stops at a paddle's face (300 and 9700)
 * until the next reading says whether it was hit or missed. */
function ballNow(now) {
	const b = ball.base;
	if (!b) return { x: ball.x, y: ball.y };
	const ticks = Math.min(Math.max(0, now - b.at), 300) / 1000 * 30;
	let x = b.x + b.vx * ticks, y = b.y + b.vy * ticks;
	if (y < 0) y = -y; else if (y > 10000) y = 20000 - y;
	if (b.x >= 300 && b.x <= 9700) x = Math.max(300, Math.min(9700, x));
	return { x, y };
}
/* Court units to the picture: the ball touches the left paddle's face (x 30) at 300 and the right one's (x 730) at 9700 */
const ballLeft = x => 30 + (x - 300) * (730 - 11 - 30) / 9400;

function animate(now) {
	const k = 0.35, p = ballNow(now || performance.now());
	if (Math.abs(p.x - ball.x) > 2500 || Math.abs(p.y - ball.y) > 2500) { ball.x = p.x; ball.y = p.y; }   /* a new serve jumps */
	else { ball.x += (p.x - ball.x) * 0.6; ball.y += (p.y - ball.y) * 0.6; }
	paddles.l += (paddles.tl - paddles.l) * k; paddles.r += (paddles.tr - paddles.r) * k;
	$('#ball').setAttribute('x', ballLeft(ball.x).toFixed(1));
	$('#ball').setAttribute('y', (ball.y / 10000 * 369).toFixed(1));
	$('#pL').setAttribute('y', (paddles.l / 10000 * 380 - 34).toFixed(1));
	$('#pR').setAttribute('y', (paddles.r / 10000 * 380 - 34).toFixed(1));
	requestAnimationFrame(animate);
}

/*==================================================== Port check */
const checks = [];
let proto = 'tcp';
function drawChecks() {
	if (!checks.length) return;
	$('#cBody').innerHTML = checks.map(c => '<tr><td class="num">' + clock(c.at) + '</td><td>' + esc(c.address) + (c.ip && c.ip !== c.address ? ' <span class="hint">' + esc(c.ip) + '</span>' : '') + '</td><td>' + esc(c.proto + ' ' + c.port) + '</td>' +
		'<td><span class="res-' + (c.kind || 'quiet') + '">' + esc(c.result) + '</span></td><td class="opt hint">' + esc(c.details || '') + '</td></tr>').join('');
}
async function runCheck(e) {
	e.preventDefault();
	const address = $('#cAddr').value.trim(), port = +$('#cPort').value;
	if (!address) { $('#cAddr').focus(); return; }
	if (!(port >= 1 && port <= 65535)) { $('#cPort').focus(); Kit.toast('The port must be 1 to 65535.', 'info'); return; }
	const go = $('#cGo');
	go.disabled = true; go.textContent = 'Checking…';
	try {
		const r = await Kit.post('check', { address, proto, port, repeat: $('#cRep').checked });
		checks.unshift(r);
		checks.length = Math.min(checks.length, 20);
		drawChecks();
		if (r.tries > 1) loadResults();
	} catch (err) { Kit.toast('Check not run: ' + err.message, 'bad'); }
	go.disabled = false; go.textContent = 'Check';
}

/*==================================================== Results */
let results = [];
function when(t) {
	const d = new Date(t * 1000), today = new Date();
	const y = new Date(today); y.setDate(today.getDate() - 1);
	const day = d.toDateString() === today.toDateString() ? 'Today' : d.toDateString() === y.toDateString() ? 'Yesterday' : (d.getMonth() + 1) + '-' + two(d.getDate());
	return day + ' ' + two(d.getHours()) + ':' + two(d.getMinutes());
}
function drawResults() {
	$('#rBody').innerHTML = results.length ? results.map(r => {
		const rtt = r.rttAvgMs != null ? r.rttAvgMs + ' / ' + r.rttWorstMs + ' ms' : '–';
		return '<tr><td>' + when(r.at) + '</td><td>' + esc(r.camera || '') + '</td><td class="opt2">' + esc(r.ip || '–') + '</td>' +
			'<td>' + esc(r.proto ? r.proto + ' ' + r.port : '–') + '</td><td>' + esc(r.test || '') + '</td>' +
			'<td><span class="' + (r.problem ? 'res-bad' : '') + '">' + esc(r.result || '') + '</span></td><td class="num opt">' + (r.game ? mmss(r.seconds || 0) : '–') + '</td>' +
			'<td class="num opt">' + rtt + '</td><td class="num opt">' + (r.lost != null ? r.lost : '–') + '</td></tr>';
	}).join('') : '<tr><td colspan="9" class="hint">No matches yet.</td></tr>';
}
async function loadResults() {
	try { results = (await Kit.get('results')).results || []; drawResults(); } catch (e) { /* shown by Live */ }
}
function exportResults() {
	const cols = ['When', 'Against', 'IP', 'Protocol', 'Port', 'Test', 'Result', 'Seconds', 'Round trip avg ms', 'Round trip worst ms', 'Lost'];
	const q = v => '"' + String(v == null ? '' : v).replace(/"/g, '""') + '"';
	const rows = results.map(r => [new Date(r.at * 1000).toISOString(), r.camera, r.ip, r.proto, r.port, r.test, r.result, r.seconds, r.rttAvgMs, r.rttWorstMs, r.lost].map(q).join(','));
	const blob = new Blob([cols.map(q).join(',') + '\r\n' + rows.join('\r\n') + '\r\n'], { type: 'text/csv' });
	const a = document.createElement('a');
	a.href = URL.createObjectURL(blob);
	a.download = 'port-testing-results-' + ((Kit.device() || {}).serial || 'camera') + '-' + Kit.fmt.date() + '.csv';
	a.click();
	setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}
async function clearResults() {
	if (!await Kit.ask({ title: 'Clear the results?', text: 'All ' + results.length + ' results on this camera are deleted. This cannot be undone.', ok: 'Clear', logged: true })) return;
	try { await Kit.post('results', { action: 'clear' }); loadResults(); Kit.toast('Results cleared.', 'info'); }
	catch (e) { Kit.toast('Could not clear: ' + e.message, 'bad'); }
}

/*==================================================== Settings */
function minuteOptions(sel, upTo) { sel.innerHTML = Array.from({ length: upTo }, (_, i) => '<option value="' + (i + 1) + '">' + (i + 1) + ' min</option>').join(''); }
function readSetup() {
	return { networks: $('#sNet').value.trim(), controlPort: +$('#sCtl').value, battleshipPort: +$('#sBs').value, pongPort: +$('#sPong').value,
		defaultMinutes: +$('#sDef').value, longestMinutes: +$('#sLong').value, troubleRttMs: +$('#sRtt').value, troubleLossPct: +$('#sLoss').value };
}
function showSetup() {
	$('#sNet').value = setup.networks || '';
	$('#sCtl').value = setup.controlPort; $('#sBs').value = setup.battleshipPort; $('#sPong').value = setup.pongPort;
	minuteOptions($('#sLong'), 15);
	$('#sLong').value = String(setup.longestMinutes);
	minuteOptions($('#sDef'), setup.longestMinutes || 15);
	$('#sDef').value = String(setup.defaultMinutes);
	$('#sRtt').value = setup.troubleRttMs; $('#sLoss').value = setup.troubleLossPct;
	foot2.dirty(false);
	fillMinutes();
}
async function loadSetup() { setup = await Kit.get('setup'); showSetup(); }
function setupDirty() {
	if (document.activeElement === $('#sLong')) { const d = $('#sDef').value; minuteOptions($('#sDef'), +$('#sLong').value); $('#sDef').value = String(Math.min(+d, +$('#sLong').value)); }
	const now = readSetup(), keys = Object.keys(now);
	foot2.dirty(keys.some(k => String(now[k]) !== String(setup[k])));
}
function drawWorks() {
	[['#wDB', 'data_bender', 'Data Bender'], ['#wRM', 'resource_monitor', 'Resource Monitor']].forEach(([sel, id, name]) => {
		const a = Kit.app(id);
		const st = !a ? ['s-dis', 'not installed'] : a.status === 'Running' ? ['s-listen', 'running'] : ['s-prob', a.status.toLowerCase()];
		$(sel).innerHTML = '<span class="status ' + st[0] + '">' + esc(name) + '</span><span class="hint small">' + esc(st[1]) + '</span>';
	});
}

/*==================================================== start */
document.addEventListener('DOMContentLoaded', () => {
	Kit.start({ name: 'Port Testing', tabs: [{ id: 'check', label: 'Port check' }, { id: 'play', label: 'Play' }, { id: 'devices', label: 'Devices' }, { id: 'results', label: 'Results' }, { id: 'settings', label: 'Settings' }],
		onTab(id) { curTab = id; if (id === 'play') poll(); if (id === 'results') loadResults(); if (id === 'devices') loadDevices(true).catch(() => {}); } });

	table = Kit.items($('#items'), {
		noun: 'device', nameLabel: 'Device',
		columns: [{ label: 'Round trip', width: '12%', cell: d => d.rttMs != null && d.enabled ? esc(ms(d.rttMs)) : '<span class="hint">–</span>' },
			{ label: 'Pair code', width: '12%', cell: d => codes[d.id] ? 'New, not saved' : d.pairSet ? 'Set' : '<span class="hint">Not set</span>' }],
		sub: d => d.address + (d.ip && d.ip !== d.address ? ' · ' + d.ip : ''),
		status,
		info: () => 'Invites on TCP ' + (setup.controlPort || 5300) + ', Battleship TCP ' + (setup.battleshipPort || 5301) + ', Pong UDP ' + (setup.pongPort || 5302) + '.',
		onToggle(d, on) { d.enabled = on; markDirty(); },
		onTest: test,
		onLog: d => log.filterTo(d.name),
		onEdit: edit,
		rowClick: true
	});
	foot = Kit.footer($('#foot'), {
		async onSave() {
			const list = devices.map(d => Object.assign({ id: d.id, name: d.name, address: d.address, enabled: d.enabled }, codes[d.id] ? { pairCode: codes[d.id] } : {}));
			await Kit.post('cameras', { cameras: list });
			codes = {};
			await loadDevices();
			copy.refresh();
		},
		onCancel() { devices = clone(savedDevices); codes = {}; markDirty(); }
	});
	foot2 = Kit.footer($('#foot2'), {
		async onSave() { const v = readSetup(); await Kit.post('setup', v); await loadSetup(); copy.refresh(); },
		onCancel() { showSetup(); }
	});
	['#sNet', '#sCtl', '#sBs', '#sPong', '#sDef', '#sLong', '#sRtt', '#sLoss'].forEach(s => { $(s).addEventListener('input', setupDirty); $(s).addEventListener('change', setupDirty); });
	log = Kit.log($('#log'), { itemLabel: 'Device or part', button: '#log-btn',
		hint: 'Matches, invites, port checks and tests. Newest at the top; the last 100 lines are kept.',
		columns: [{ key: 'what', label: 'What happened' }, { key: 'detail', label: 'Details' }, { key: 'who', label: 'Who' }] });
	copy = Kit.configio($('#copy'), { onDone: () => { loadDevices().catch(() => {}); loadSetup().catch(() => {}); } });

	$('#add').onclick = () => edit({ enabled: true, name: '', address: '' });
	$$('#game button').forEach(b => { b.onclick = () => setGame(b.dataset.g); });
	$$('#proto button').forEach(b => { b.onclick = () => { proto = b.dataset.p; $$('#proto button').forEach(x => x.classList.toggle('on', x === b)); }; });
	$('#opp').onchange = drawControls;
	$('#start').onclick = start;
	$('#stop').onclick = stop;
	$('#checkForm').addEventListener('submit', runCheck);
	$('#rExport').onclick = exportResults;
	$('#rClear').onclick = clearResults;

	Kit.onApps(() => { drawWorks(); table.render(devices); });
	document.addEventListener('visibilitychange', () => { if (!document.hidden) poll(); });

	grid($('#gA')); grid($('#gB'));
	drawWorks();
	loadSetup().catch(e => Kit.toast('Could not read the settings: ' + e.message, 'bad'));
	loadDevices().catch(e => Kit.toast('Could not read the devices: ' + e.message, 'bad'));
	loadResults();
	poll();
	setInterval(() => { if (!foot.isDirty() && curTab === 'devices' && !document.hidden) loadDevices(true).catch(() => {}); }, 10000);
	requestAnimationFrame(animate);
});
})();

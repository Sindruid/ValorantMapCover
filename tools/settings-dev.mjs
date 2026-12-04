// The settings page without OBS: serves data/settings/ and data/update/ with a fake API, so the
// page can be worked on (and screenshotted) on its own.
//   node tools/settings-dev.mjs [port] [snapshot.rgba]
// Open http://127.0.0.1:<port>/settings/?k=<scenario>. The key picks what the fake OBS says:
//   found (default), search, gone (minimap not on screen), off, hidden, many, empty, update,
//   display (on a 16:10 Display Capture), window (on a Window Capture with its title bar)
// snapshot.rgba: 512x256 RGBA (the game, then the covered map) for the preview; grey without one.
import { createServer } from 'node:http';
import { readFileSync, existsSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const data = path.join(here, '..', 'data');
const port = +(process.argv[2] || 8790);
const snapFile = process.argv[3];
const SNAP = 256;
let snap = snapFile && existsSync(snapFile) ? readFileSync(snapFile) : null;
if (!snap || snap.length !== SNAP * 2 * SNAP * 4) {
	snap = Buffer.alloc(SNAP * 2 * SNAP * 4);
	for (let i = 0; i < snap.length; i += 4) { snap[i] = 40; snap[i + 1] = 40; snap[i + 2] = 48; snap[i + 3] = 255; }
}

const base = {
	blend: 20, mates: 100, img: 0, auto: true, debug: false, img_round: true, show_self: true,
	blur: 2, smooth: 0.15, detail: 0, img_scale: 1, hold: 1.5, cx: 227.5, cy: 251, radius: 210.5, image: '',
};
const sessions = new Map();   // scenario -> its covers' settings (changes stick while it runs)
function covers(sc) {
	if (!sessions.has(sc)) {
		const one = (uuid, name, parent, extra = {}) => ({
			uuid, name, parent, parent_uuid: 'p-' + uuid, enabled: true, showing: true, active: true, age: 0.02,
			seen: 1, absent: 0, fit: 0.96, searching: false, map: 'Sunset', map_by_log: true, track: 1, match: 0.71, width: 1920, height: 1080, img_ok: true, img_w: 0, img_h: 0, settings: { ...base }, ...extra,
		});
		let list = [one('a1', 'Valorant Map Cover', 'Valorant', { parent_uuid: 's1' })];
		if (sc === 'display') list[0] = { ...list[0], parent: 'Display', parent_uuid: 's2', width: 1920, height: 1200, seen: 0, absent: 4 };
		if (sc === 'window') list[0] = { ...list[0], parent: 'Valorant (window)', parent_uuid: 's4', width: 1920, height: 1111, searching: true, seen: 0 };
		if (sc === 'search') list[0] = { ...list[0], seen: 0, absent: 3.2, searching: true };
		if (sc === 'gone') list[0] = { ...list[0], seen: 0, absent: 0.6 };
		if (sc === 'placing') list[0] = { ...list[0], track: 0, match: 0.2 };
		if (sc === 'looked') list[0] = { ...list[0], map: 'Ascent', map_by_log: false };
		if (sc === 'nomap') list[0] = { ...list[0], map: '', track: -1, match: -1 };
		if (sc === 'off') list[0] = { ...list[0], enabled: false };
		if (sc === 'hidden') list[0] = { ...list[0], showing: false, active: false, age: 40 };
		if (sc === 'many') list.push(one('b2', 'Valorant Map Cover', 'Valorant (1440p)', { active: false, width: 2560, height: 1440 }));
		if (sc === 'empty') list = [];
		sessions.set(sc, list);
	}
	return sessions.get(sc);
}
const sources = [
	{ name: 'Valorant', uuid: 's1', kind: 'Game Capture', id: 'game_capture', has: false },
	{ name: 'Display', uuid: 's2', kind: 'Display Capture', id: 'monitor_capture', has: false },
	{ name: 'Valorant (window)', uuid: 's4', kind: 'Window Capture', id: 'window_capture', has: false },
	{ name: 'Webcam', uuid: 's3', kind: 'Video Capture Device', id: 'dshow_input', has: false },
	{ name: 'Last match', uuid: 's5', kind: 'Media Source', id: 'ffmpeg_source', has: false },
	{ name: 'Logo', uuid: 's6', kind: 'Image', id: 'image_source', has: false },
	{ name: 'Alerts', uuid: 's7', kind: 'Browser', id: 'browser_source', has: false },
];

const images = new Map();   // filter uuid -> { bytes, type } (POST image)
const uninst = { phase: 'idle', gone: false };   // the fake Uninstall (see self-update below)
const TYPES = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8', '.css': 'text/css; charset=utf-8' };
function body(req) {
	return new Promise((res) => { let b = ''; req.on('data', (c) => (b += c)); req.on('end', () => res(b)); });
}
function bytes(req) {
	return new Promise((res) => { const b = []; req.on('data', (c) => b.push(c)); req.on('end', () => res(Buffer.concat(b))); });
}
createServer(async (req, res) => {
	const u = new URL(req.url, 'http://x');
	const sc = u.searchParams.get('k') || 'found';
	const json = (o, s = 200) => { res.writeHead(s, { 'Content-Type': 'application/json' }); res.end(JSON.stringify(o)); };
	if (u.pathname === '/settings/api/state') {
		const list = covers(sc);
		return json({ version: '0.1.0', hotkey: sc === 'off' ? '' : 'Ctrl + Shift + M', collection: 'Dev', maps: { log: sc !== 'nomap', map: 'Sunset', known: 13, ready: 13, error: '' }, covers: list, sources: sources.map((s) => ({ ...s, has: list.some((c) => c.parent_uuid === s.uuid) })) });
	}
	if (u.pathname === '/settings/api/snapshot') {
		const c = covers(sc).find((x) => x.uuid === u.searchParams.get('f'));
		if (!c || !c.enabled || c.age > 2) { res.writeHead(204); return res.end(); }
		res.writeHead(200, { 'Content-Type': 'application/octet-stream' });
		return res.end(snap);
	}
	if (u.pathname === '/settings/api/image') {
		const c = covers(sc).find((x) => x.uuid === u.searchParams.get('f'));
		if (!c) return json({ error: "That filter isn't there any more." }, 404);
		if (req.method === 'GET') {
			const im = images.get(c.uuid);
			if (!im) return json({ error: 'no picture' }, 404);
			res.writeHead(200, { 'Content-Type': im.type });
			return res.end(im.bytes);
		}
		const b = await bytes(req);
		const ext = b[0] === 0x89 && b[1] === 0x50 ? 'png' : b.subarray(0, 4).toString('latin1') === 'GIF8' ? 'gif'
			: b[0] === 0xff && b[1] === 0xd8 ? 'jpg' : b.subarray(8, 12).toString('latin1') === 'WEBP' ? 'webp' : '';
		if (!ext) return json({ error: "That isn't a picture Map Cover can use. Pick a PNG, JPG, GIF or WebP." }, 415);
		await new Promise((r) => setTimeout(r, 600));   // (like OBS loading it)
		images.set(c.uuid, { bytes: b, type: 'image/' + (ext === 'jpg' ? 'jpeg' : ext) });
		c.settings.image = `image-${Date.now().toString(16)}.${ext}`;
		if (!c.settings.img) c.settings.img = 100;
		c.img_w = 512; c.img_h = 512;
		return json({ ok: true });
	}
	if (u.pathname === '/settings/api/update' && req.method === 'POST') {
		const b = JSON.parse(await body(req));
		const c = covers(sc).find((x) => x.uuid === b.f);
		if (!c) return json({ error: "That filter isn't there any more." }, 404);
		Object.assign(c.settings, b.patch);
		return json({ ok: true });
	}
	if (u.pathname === '/settings/api/action' && req.method === 'POST') {
		const b = JSON.parse(await body(req));
		const list = covers(sc);
		if (b.act === 'enable') { const c = list.find((x) => x.uuid === b.f); if (c) c.enabled = !!b.on; return json({ ok: true }); }
		if (b.act === 'image_clear') { const c = list.find((x) => x.uuid === b.f); if (c) { c.settings.image = ''; c.settings.img = 0; images.delete(c.uuid); } return json({ ok: true }); }
		if (b.act === 'reset') { const c = list.find((x) => x.uuid === b.f); if (c) c.settings = { ...base, blend: 100, mates: 0, blur: 12 }; return json({ ok: true }); }
		if (b.act === 'add') {
			const s = sources.find((x) => x.uuid === b.source);
			list.push({ uuid: 'n' + Date.now(), name: 'Valorant Map Cover', parent: s.name, parent_uuid: s.uuid, enabled: true, showing: true, active: true, age: 0.02,
				seen: -1, absent: 0, fit: -1, searching: false, width: 1920, height: 1080, settings: { ...base, ...b.settings } });
			return json({ ok: true, f: list[list.length - 1].uuid });
		}
		return json({ error: 'unknown action' }, 400);
	}
	if (u.pathname === '/settings/api/self-update') {
		// the Uninstall dialog (data/update/uninstall.js): the prompt, then OBS "closes" for good
		const U = { u_phase: uninst.phase, u_error: '', u_hint: '', u_blocked: '', folder: 'C:\ProgramData\obs-studio\plugins\mapcover',
			config_folder: 'C:\Users\you\AppData\Roaming\obs-studio\plugin_config\mapcover' };
		if (uninst.gone) { req.socket.destroy(); return; }
		const what = u.searchParams.get('do');
		if (req.method === 'POST' && what === 'uninstall') {
			const scenes = u.searchParams.get('scenes') === '1';
			const step = (phase, ms) => new Promise((r) => setTimeout(() => { uninst.phase = phase; r(); }, ms));
			uninst.phase = 'permission';
			step(scenes ? 'cleaning' : 'closing', 2500).then(() => (scenes ? step('closing', 1200) : null)).then(() => setTimeout(() => { uninst.gone = true; }, 2500));
			return json({ ok: true });
		}
		if (req.method === 'POST') return json({ ok: true });
		if (sc !== 'update') return json({ current: '0.1.0', latest: '0.1.0', available: false, checked: true, phase: 'idle', progress: 0, blocked: '', manual: false, page_url: 'https://sindruid.com/streamtools/valorant-map-cover', ready: true, ...U });
		return json({ current: '0.1.0', latest: '0.2.0', available: true, checked: true, bytes: 2400000, phase: 'idle', progress: 0, error: '', hint: '', blocked: '', manual: false, page_url: 'https://sindruid.com/streamtools/valorant-map-cover', updated_from: '', failed_to: '', ready: true, ...U });
	}
	const m = u.pathname.match(/^\/(settings|update)\/([a-z.]*)$/);
	if (m) {
		const f = path.join(data, m[1], m[2] || 'index.html');
		if (existsSync(f)) {
			res.writeHead(200, { 'Content-Type': TYPES[path.extname(f)] || 'application/octet-stream', 'Cache-Control': 'no-store' });
			return res.end(readFileSync(f));
		}
	}
	res.writeHead(404);
	res.end('not found');
}).listen(port, '127.0.0.1', () => console.log(`settings page (fake OBS): http://127.0.0.1:${port}/settings/?k=found`));

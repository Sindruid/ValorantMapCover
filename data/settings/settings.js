// Valorant Map Cover's settings page (served by the plugin on 127.0.0.1, see src/settings.cpp).
// Every change applies at once: only the keys that changed go to OBS. The preview asks the filter
// for a small before/after picture several times a second while the page is visible.
'use strict';

(() => {
	const KEY = new URLSearchParams(location.search).get('k') || '';
	const $ = (id) => document.getElementById(id);
	const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

	function api(path, init) {
		const sep = path.includes('?') ? '&' : '?';
		return fetch(`/settings/api/${path}${sep}k=${encodeURIComponent(KEY)}`, { cache: 'no-store', ...init });
	}
	async function post(path, body) {
		const r = await api(path, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
		let j = {};
		try { j = await r.json(); } catch { /* empty */ }
		if (!r.ok) throw new Error(j.error || r.statusText || 'error');
		return j;
	}

	function el(tag, props = {}, ...kids) {
		const n = document.createElement(tag);
		for (const [k, v] of Object.entries(props)) {
			if (v == null || v === false) continue;
			if (k === 'class') n.className = v;
			else if (k === 'text') n.textContent = v;
			else if (k === 'html') n.innerHTML = v;
			else if (k.startsWith('on')) n.addEventListener(k.slice(2), v);
			else n.setAttribute(k, v === true ? '' : v);
		}
		for (const c of kids.flat()) if (c != null && c !== false) n.append(c instanceof Node ? c : document.createTextNode(String(c)));
		return n;
	}
	const store = {
		get(k, d) { try { const v = localStorage.getItem('mapcover.' + k); return v == null ? d : JSON.parse(v); } catch { return d; } },
		set(k, v) { try { localStorage.setItem('mapcover.' + k, JSON.stringify(v)); } catch { /* private mode */ } },
	};

	// ------------------------------------------------------------------ what the page offers

	const PRESETS = [
		{ id: 'mates', name: 'Clean map', desc: 'The map stays readable. Teammates and every vision cone are gone; you stay.',
			s: { mates: 100, blend: 0, img: 0 } },
		{ id: 'slight', name: 'Slight blend', badge: 'Recommended', desc: 'The clean map, softly blended into the game.',
			s: { mates: 100, blend: 12, blur: 1, img: 0 } },
		{ id: 'whole', name: 'Whole map hidden', desc: 'The minimap fills with the game around it. Nothing left to read.',
			s: { blend: 100, mates: 0, img: 0 } },
		{ id: 'img', name: 'Your image', desc: 'Your own picture or GIF sits exactly over the minimap.', needsImage: true,
			s: { blend: 100, img: 100, mates: 0 } },
	];
	const LAYER_KEYS = ['mates', 'blend', 'img'];
	const IMG_TYPES = 'image/png,image/jpeg,image/gif,image/webp,image/bmp';
	const IMG_MAX = 32 * 1024 * 1024;

	const pct = (v) => Math.round(v * 100) + '%';
	const LAYERS = [
		{ key: 'mates', onOff: true, name: 'Clean map', desc: 'The minimap is redrawn from a clean picture of the map, turned and placed exactly where Valorant draws it: no teammates, no vision cones, no markers. While it can’t place the map (a moment after a new map loads) the minimap is filled with the game around it instead.', subs: [
			{ type: 'toggle', key: 'show_self', label: 'Show yourself', hint: 'Your own icon (the pale-yellow outline) shows through. Teammates and the spike stay hidden.' },
		] },
		{ key: 'blend', name: 'Blend into the game', desc: 'The minimap fills with the colours of the game around it. At 100% the map is gone; below that the cleaned map shows through, softly.', subs: [
			{ type: 'range', key: 'blur', label: 'Blur what shows through', hint: 'Below 100% only', min: 0, max: 16, step: 1, fmt: (v) => (v == 0 ? 'Sharp' : v + ' px') },
			{ type: 'range', key: 'smooth', label: 'Smoothing', hint: 'Higher is calmer while you move', min: 0, max: 1, step: 0.01, fmt: (v) => (v == 0 ? 'Off' : (+v).toFixed(2) + ' s') },
			{ type: 'range', key: 'detail', label: 'Mirrored edge texture', hint: 'Game texture at the edge', min: 0, max: 1, step: 0.01, fmt: (v) => (v == 0 ? 'Off' : pct(v)) },
		] },
		{ key: 'img', name: 'Your image', image: true, desc: 'A picture or GIF of your own, placed exactly over the minimap and fading with it: a logo, an emote, channel art. On top of everything else.', subs: [
			{ type: 'range', key: 'img_scale', label: 'Size', hint: '100% is exactly the minimap', min: 0.5, max: 1.5, step: 0.01, fmt: (v) => pct(v) },
			{ type: 'toggle', key: 'img_round', label: 'Cut to the minimap’s circle', hint: 'Off: the whole picture shows, fitted inside. Best for logos with a see-through background.' },
		] },
	];

	// ------------------------------------------------------------------ state

	let st = null;           // the last /state
	let sel = decodeURIComponent(location.hash.slice(1) || '') || store.get('sel', '');
	let gone = 0;            // when OBS stopped answering
	const local = {};        // key -> { v, t }: changed here, not yet seen back from OBS
	let builtFor = '';       // the filter the controls were built for
	const ctl = {};          // key -> { set(v) } for each control

	const cover = () => (st && st.covers.find((c) => c.uuid === sel)) || null;
	function val(key) {
		const c = cover();
		const l = local[key];
		if (l && Date.now() - l.t < 2500) return l.v;
		return c ? c.settings[key] : undefined;
	}
	const settings = () => {
		const c = cover();
		if (!c) return {};
		const s = { ...c.settings };
		for (const k of Object.keys(local)) s[k] = val(k);
		return s;
	};

	// ------------------------------------------------------------------ saving

	let pending = {}, sendTimer = null, inflight = null;
	function change(patch) {
		const now = Date.now();
		for (const [k, v] of Object.entries(patch)) local[k] = { v, t: now };
		Object.assign(pending, patch);
		saved('busy', 'Saving…');
		clearTimeout(sendTimer);
		sendTimer = setTimeout(flush, 70);
		syncAll();
	}
	async function flush() {
		if (inflight) { sendTimer = setTimeout(flush, 40); return; }
		const patch = pending, f = sel;
		pending = {};
		if (!Object.keys(patch).length || !f) return;
		inflight = post('update', { f, patch })
			.then(() => saved('ok', 'Saved'))
			.catch((e) => { saved('err', 'Not saved'); toast(`Couldn’t save: ${e.message}`, 'err'); for (const k of Object.keys(patch)) delete local[k]; })
			.finally(() => { inflight = null; });
		await inflight;
		const now = Date.now();
		for (const k of Object.keys(patch)) if (local[k]) local[k].t = now;   // (until /state has it)
	}
	let savedTimer = null;
	function saved(kind, text) {
		const n = $('saved');
		n.className = 'saved ' + kind;
		n.textContent = text;
		clearTimeout(savedTimer);
		if (kind === 'ok') savedTimer = setTimeout(() => n.classList.add('fade'), 1600);
	}
	let toastTimer = null;
	function toast(text, kind = '') {
		const n = $('toast');
		n.className = 'toast ' + kind;
		n.textContent = text;
		n.hidden = false;
		clearTimeout(toastTimer);
		toastTimer = setTimeout(() => { n.classList.add('out'); setTimeout(() => (n.hidden = true), 450); }, 3800);
	}

	// ------------------------------------------------------------------ controls

	function fillRange(input) {
		const lo = +input.min, hi = +input.max;
		input.style.setProperty('--pct', ((+input.value - lo) / (hi - lo)) * 100 + '%');
	}

	function rangeRow(sub) {
		const id = 'r_' + sub.key;
		const input = el('input', { type: 'range', id, min: sub.min, max: sub.max, step: sub.step });
		const out = el('span', { class: 'value' });
		input.addEventListener('input', () => { fillRange(input); out.textContent = sub.fmt(+input.value); change({ [sub.key]: +input.value }); });
		const row = el('div', { class: 'row' },
			el('label', { class: 'lbl', for: id }, sub.label, sub.hint ? el('span', { class: 'hint', text: sub.hint }) : null),
			input, out);
		ctl[sub.key] = { set(v) { if (document.activeElement !== input) input.value = v; fillRange(input); out.textContent = sub.fmt(+input.value); } };
		return row;
	}

	function toggleRow(sub) {
		const id = 't_' + sub.key;
		const input = el('input', { type: 'checkbox', id });
		input.addEventListener('change', () => change({ [sub.key]: input.checked }));
		ctl[sub.key] = { set(v) { input.checked = !!v; } };
		return el('div', { class: 'row toggle-row' },
			el('label', { class: 'lbl', for: id }, sub.label, sub.hint ? el('span', { class: 'hint', text: sub.hint }) : null),
			el('label', { class: 'toggle' }, input, el('span', { class: 'toggle-track' })));
	}

	function layerBlock(L) {
		const sw = el('input', { type: 'checkbox', 'aria-label': L.name });
		const strength = el('input', { type: 'range', min: 1, max: 100, step: 1, 'aria-label': L.name + ' strength' });
		// type any whole percent here, or drag the slider
		const num = el('input', { type: 'number', class: 'pct-in', min: 1, max: 100, step: 1, inputmode: 'numeric', 'aria-label': L.name + ' strength in percent' });
		const out = el('span', { class: 'value pct' }, num, el('span', { class: 'pct-sign', text: '%' }));
		const subBox = L.subs ? el('div', { class: 'sub' }, L.subs.map((s) => (s.type === 'toggle' ? toggleRow(s) : rangeRow(s)))) : null;
		const picker = L.image ? imagePicker() : null;
		const block = el('div', { class: 'layer' + (L.image ? ' image-layer' : '') },
			el('div', { class: 'layer-head' },
				el('label', { class: 'toggle' }, sw, el('span', { class: 'toggle-track' })),
				el('div', { class: 'layer-name', text: L.name }),
				el('div', { class: 'layer-desc', text: L.desc })),
			picker,
			L.onOff ? null : el('div', { class: 'strength' }, strength, out),
			L.onOff ? null : el('div', { class: 'ticks', style: 'margin-left:52px;margin-right:76px', 'aria-hidden': 'true' }, Array.from({ length: 10 }, () => el('i'))),
			subBox);
		const remember = (v) => { if (v > 0) store.set(`last.${L.key}`, v); };
		sw.addEventListener('change', () => {
			if (L.image && sw.checked && !hasImage()) {
				sw.checked = false;   // a picture first: on once it's in
				chooseImage();
				return;
			}
			const v = sw.checked ? (L.onOff ? 100 : store.get(`last.${L.key}`, 100)) : 0;
			change({ [L.key]: v });
		});
		if (L.image) dropTarget(block);
		const setTo = (v) => {
			fillRange(strength);
			remember(v);
			change({ [L.key]: v });
		};
		strength.addEventListener('input', () => { num.value = strength.value; setTo(+strength.value); });
		num.addEventListener('input', () => {
			const v = Math.round(+num.value);
			if (!num.value || !(v >= 1 && v <= 100)) return;   // still typing, or out of range
			strength.value = v;
			setTo(v);
		});
		num.addEventListener('change', () => { num.value = Math.min(100, Math.max(1, Math.round(+num.value) || +strength.value)); num.dispatchEvent(new Event('input')); });
		num.addEventListener('keydown', (e) => { if (e.key === 'Enter') num.blur(); });
		ctl[L.key] = {
			set(v) {
				v = +v || 0;
				sw.checked = v > 0;
				block.classList.toggle('off', v <= 0);
				if (document.activeElement !== strength) strength.value = Math.max(1, v);
				if (document.activeElement !== num) num.value = Math.max(1, v);
				strength.disabled = num.disabled = v <= 0;
				fillRange(strength);
				out.classList.toggle('is-off', v <= 0);
				if (subBox) subBox.hidden = v <= 0;
			},
		};
		return block;
	}

	// ------------------------------------------------------------------ your image

	const hasImage = () => { const c = cover(); return !!(c && c.settings.image); };
	const fileInput = el('input', { type: 'file', accept: IMG_TYPES, hidden: true });
	document.body.append(fileInput);
	let afterUpload = null;   // what to do once the picture is in (a preset that needed it)
	function chooseImage(then = null) {
		afterUpload = then;
		fileInput.value = '';
		fileInput.click();
	}
	fileInput.addEventListener('change', () => { if (fileInput.files[0]) upload(fileInput.files[0]); });

	let uploading = false;
	async function upload(file) {
		const f = sel, then = afterUpload;
		afterUpload = null;
		if (!f || uploading) return;
		if (file.size > IMG_MAX) { toast('That file is over 32 MB. Pick a smaller picture or GIF.', 'err'); return; }
		if (file.type && !IMG_TYPES.split(',').includes(file.type)) { toast('Pick a PNG, JPG, GIF or WebP picture.', 'err'); return; }
		uploading = true;
		syncImage();
		saved('busy', 'Adding your picture…');
		try {
			const r = await api('image?f=' + encodeURIComponent(f), { method: 'POST', headers: { 'Content-Type': file.type || 'application/octet-stream' }, body: file });
			let j = {};
			try { j = await r.json(); } catch { /* empty */ }
			if (!r.ok) throw new Error(j.error || r.statusText);
			delete local.img;
			saved('ok', 'Saved');
			await refresh();
			if (then) then();
			else toast(/gif/i.test(file.type) ? 'Your GIF is over the minimap.' : 'Your picture is over the minimap.');
		} catch (e) {
			saved('err', 'Not saved');
			toast(e.message, 'err');
		}
		uploading = false;
		syncImage();
	}

	async function removeImage() {
		try {
			await post('action', { act: 'image_clear', f: sel });
			delete local.img;
			await refresh();
			toast('Picture removed.');
		} catch (e) {
			toast(`Couldn’t remove it: ${e.message}`, 'err');
		}
	}

	// drop a file anywhere on the layer
	function dropTarget(box) {
		let depth = 0;
		const files = (e) => e.dataTransfer && [...e.dataTransfer.items || []].some((i) => i.kind === 'file');
		box.addEventListener('dragenter', (e) => { if (!files(e)) return; e.preventDefault(); depth++; box.classList.add('drop'); });
		box.addEventListener('dragover', (e) => { if (!files(e)) return; e.preventDefault(); e.dataTransfer.dropEffect = 'copy'; });
		box.addEventListener('dragleave', () => { if (--depth <= 0) { depth = 0; box.classList.remove('drop'); } });
		box.addEventListener('drop', (e) => {
			e.preventDefault();
			depth = 0;
			box.classList.remove('drop');
			const file = e.dataTransfer.files[0];
			if (file) upload(file);
		});
	}

	let imgView = null;
	function imagePicker() {
		const thumb = el('img', { class: 'img-thumb-pic', alt: '' });
		const tile = el('button', { type: 'button', class: 'img-thumb', title: 'Choose a picture or GIF', onclick: () => chooseImage() }, thumb);
		const name = el('div', { class: 'img-name' });
		const info = el('div', { class: 'img-info' });
		const choose = el('button', { type: 'button', class: 'small', onclick: () => chooseImage() });
		const remove = el('button', { type: 'button', class: 'small ghost', text: 'Remove', onclick: removeImage });
		const box = el('div', { class: 'img-pick' }, tile, el('div', { class: 'img-text' }, name, info), el('div', { class: 'img-buttons' }, choose, remove));
		box.addEventListener('click', (e) => { if (box.classList.contains('no-img') && !e.target.closest('button')) chooseImage(); });
		imgView = { box, tile, thumb, name, info, choose, remove, src: '' };
		return box;
	}

	function syncImage() {
		const v = imgView, c = cover();
		if (!v || !c) return;
		const s = settings();
		const has = !!c.settings.image;
		v.box.classList.toggle('no-img', !has);
		v.box.closest('.layer')?.classList.toggle('no-image', !has);
		v.box.classList.toggle('busy', uploading);
		v.tile.classList.toggle('round', s.img_round !== false);
		if (has) {
			const src = `/settings/api/image?f=${encodeURIComponent(c.uuid)}&k=${encodeURIComponent(KEY)}&v=${encodeURIComponent(c.settings.image)}`;
			if (v.src !== src) { v.src = src; v.thumb.src = src; }
		} else if (v.src) { v.src = ''; v.thumb.removeAttribute('src'); }
		const gif = /\.gif$/i.test(c.settings.image || '');
		if (uploading) {
			v.name.textContent = 'Adding your picture…';
			v.info.textContent = 'Big GIFs take a moment.';
		} else if (!has) {
			v.name.textContent = 'Drop a picture or GIF here';
			v.info.textContent = 'PNG, JPG, GIF (animated too) or WebP. A square one fits best.';
		} else if (!c.img_ok) {
			v.name.textContent = 'OBS can’t open this picture any more';
			v.info.textContent = 'Its file was moved or deleted. Choose it again.';
		} else {
			v.name.textContent = gif ? 'Your GIF' : 'Your picture';
			v.info.textContent = c.img_w && c.img_h ? `${c.img_w} × ${c.img_h}${gif ? ' · animated GIFs play on stream' : ''}` : '';
		}
		v.box.classList.toggle('bad', has && !c.img_ok && !uploading);
		v.choose.textContent = has ? 'Replace…' : 'Choose a picture…';
		v.choose.className = 'small' + (has ? '' : ' primary');
		v.choose.disabled = uploading;
		v.remove.hidden = !has || uploading;
	}

	// a preset's small picture: the minimap with what it does
	function presetArt(id) {
		const map = '<path d="M60 26h22v12h18v-9h20v30h-14v16H78v-8H64v15H44V64H34V40h26z" fill="#77777e"/>';
		const game = '<defs><radialGradient id="g_' + id + '" cx=".35" cy=".3" r=".9"><stop offset="0" stop-color="#8b7f9c"/><stop offset=".55" stop-color="#4b4658"/><stop offset="1" stop-color="#2b2a33"/></radialGradient></defs>';
		const disc = (fill) => `<circle cx="80" cy="50" r="44" fill="${fill}"/>`;
		const ring = '<circle cx="80" cy="50" r="44" fill="none" stroke="rgba(255,255,255,.35)" stroke-width="1.2"/>';
		let body = '';
		const ghosts = '<circle cx="63" cy="52" r="5.5" fill="none" stroke="rgba(63,209,198,.55)" stroke-width="1" stroke-dasharray="2 2"/><circle cx="98" cy="40" r="5.5" fill="none" stroke="rgba(63,209,198,.55)" stroke-width="1" stroke-dasharray="2 2"/>';
		if (id === 'mates') body = disc('#1d1d24') + map + ghosts + ring;
		else if (id === 'slight') body = disc('#1d1d24') + `<filter id="b_${id}"><feGaussianBlur stdDeviation="1.4"/></filter><g filter="url(#b_${id})">${map}</g>` +
			`<circle cx="80" cy="50" r="44" fill="url(#g_${id})" opacity=".5"/>` + ring;
		else if (id === 'whole') body = disc(`url(#g_${id})`) + ring;
		else {
			// a picture of your own: a landscape with a sun, in the disc
			body = `<clipPath id="c_${id}"><circle cx="80" cy="50" r="44"/></clipPath><g clip-path="url(#c_${id})">` +
				'<rect x="36" y="6" width="88" height="88" fill="#2a1712"/><circle cx="96" cy="32" r="9" fill="#e24b1a"/>' +
				'<path d="M36 76 L62 48 L80 66 L94 54 L124 82 V94 H36Z" fill="#f2f2f2" opacity=".85"/><path d="M36 86 L58 70 L76 84 L100 72 L124 90 V94 H36Z" fill="#8d8d8d"/></g>' +
				'<circle cx="80" cy="50" r="44" fill="none" stroke="#e24b1a" stroke-width="1.6"/>';
		}
		return `<svg viewBox="0 0 160 100" aria-hidden="true">${game}<rect width="160" height="100" fill="url(#g_${id})" opacity=".55"/>${body}</svg>`;
	}

	function presetMatch(s) {
		return PRESETS.find((p) => Object.entries(p.s).every(([k, v]) => (typeof v === 'boolean' ? !!s[k] === v : Math.abs((+s[k] || 0) - v) < 1e-6))) || null;
	}

	function buildPresets() {
		const box = $('presets');
		box.replaceChildren(...PRESETS.map((p) => {
			const b = el('button', { type: 'button', class: 'preset', 'data-id': p.id, 'aria-pressed': 'false' });
			b.innerHTML = presetArt(p.id);
			b.append(
				el('span', { class: 'preset-name' }, p.name, p.badge ? el('span', { class: 'badge', text: p.badge }) : null),
				el('span', { class: 'preset-desc', text: p.desc }));
			const apply = () => {
				change({ ...p.s });
				for (const k of LAYER_KEYS) if (p.s[k] > 0) store.set(`last.${k}`, p.s[k]);
			};
			b.addEventListener('click', () => {
				if (p.needsImage && !hasImage()) chooseImage(() => { apply(); toast('Your picture is over the minimap.'); });
				else apply();
			});
			return b;
		}));
	}

	function buildFinding() {
		const sw = el('input', { type: 'checkbox', 'aria-label': 'Find the minimap automatically' });
		sw.addEventListener('change', () => change({ auto: sw.checked }));
		ctl.auto = { set(v) { sw.checked = !!v; } };
		const read = el('div', { class: 'ring-read', id: 'ringRead' });
		const num = (key, label, lo, hi) => {
			const input = el('input', { type: 'number', min: lo, max: hi, step: 0.5, id: 'n_' + key });
			input.addEventListener('change', () => {
				const v = Math.min(hi, Math.max(lo, +input.value || 0));
				change({ [key]: v });
			});
			ctl[key] = { set(v) { if (document.activeElement !== input) input.value = (+v).toFixed(2).replace(/\.?0+$/, ''); } };
			return el('label', { class: 'field', for: 'n_' + key }, label, input);
		};
		const manual = el('div', { class: 'manual', id: 'manual' },
			num('cx', 'Center X', 0, 1920), num('cy', 'Center Y', 0, 1080), num('radius', 'Radius', 50, 540),
			el('span', { class: 'muted small', text: 'Pixels at 1080p. Turn on “Show probes” below to line the cyan ring up with the minimap’s ring in the preview.' }));
		$('finding').replaceChildren(
			el('div', { class: 'find-top' },
				el('label', { class: 'toggle' }, sw, el('span', { class: 'toggle-track' })),
				el('div', { class: 'layer-name', text: 'Find the minimap automatically' }),
				el('div', { class: 'layer-desc', text: 'Follows Valorant’s Minimap Size setting by itself, and remembers where it found it.' })),
			read,
			manual,
			el('div', { class: 'rows', style: 'margin-top:10px' },
				rangeRow({ key: 'hold', label: 'Keep covering after it disappears', hint: 'Through flashes and quick menus', min: 0, max: 5, step: 0.05, fmt: (v) => (+v).toFixed(2) + ' s' })),
			el('details', { class: 'adv' },
				el('summary', { text: 'Troubleshooting' }),
				el('div', { class: 'rows' },
					toggleRow({ key: 'debug', label: 'Show probes', hint: 'Cyan ring: where it looks. Green, yellow or red: the ring it found. Magenta: the map’s edges where the clean map is placed. Purple: icons found on the map. Also on stream, so turn it off after.' }))));
	}

	function build() {
		for (const k of Object.keys(ctl)) delete ctl[k];
		buildPresets();
		$('layers').replaceChildren(...LAYERS.map(layerBlock));
		buildFinding();
		builtFor = sel;
	}

	// ------------------------------------------------------------------ showing the state

	function syncAll() {
		const c = cover();
		if (!c) return;
		const s = settings();
		for (const [k, h] of Object.entries(ctl)) if (s[k] !== undefined) h.set(s[k]);
		$('manual').hidden = !!s.auto;
		const m = presetMatch(s);
		for (const b of document.querySelectorAll('.preset')) {
			const on = m && b.dataset.id === m.id;
			b.classList.toggle('on', !!on);
			b.setAttribute('aria-pressed', on ? 'true' : 'false');
		}
		$('presetState').textContent = m ? '' : 'Custom';
		syncImage();
	}

	function hotkeyHtml(h) {
		if (!h) return 'No hotkey yet: OBS → Settings → Hotkeys';
		const one = h.split(', ')[0];
		return 'Hotkey ' + one.split(' + ').map((k) => `<kbd>${k.replace(/[<>&]/g, '')}</kbd>`).join('+');
	}

	// The clean map without a map picture yet: why.
	function mapsWait() {
		const m = st.maps || {};
		if (!m.known) return m.error ? ` · Can’t get the map pictures (${m.error}): the minimap is filled in meanwhile` : ' · Getting the map pictures…';
		return m.log ? ' · Waiting for a map (Valorant’s log names it)…' : ' · Recognizing the map…';
	}

	function status(c) {
		const fmt = (v) => (+v).toFixed(2).replace(/\.?0+$/, '');
		const ring = `Ring ${fmt(c.settings.radius)} px at ${fmt(c.settings.cx)}, ${fmt(c.settings.cy)}`;
		if (!c.enabled) return { dot: 'off', title: 'Cover is off', sub: 'Turn it on with the switch at the top' + (st.hotkey ? ' or the hotkey.' : '.') };
		if (c.age > 2.5) return { dot: 'off', title: 'Not drawing', sub: `“${c.parent}” isn’t shown anywhere in OBS right now. Show it in a scene (or the preview) and the cover starts.` };
		const kind = kindOf(c.parent_uuid);
		const tip = kind === 'monitor_capture' ? ' On a Display Capture, Valorant has to run full screen on that display.'
			: kind === 'window_capture' ? ' On a Window Capture, pick Valorant’s window in its properties.' : '';
		if (c.searching) return { dot: 'search', title: 'Ready, waiting for the minimap', sub: 'The cover locks on as soon as the minimap is on screen, at any Minimap Size or place.' + tip };
		if (c.seen === 1) {
			const fit = c.fit >= 0 ? ` · fits ${Math.round(c.fit * 100)}%` : '';
			let map = '';
			if (c.track === 1) map = ` · ${c.map}${c.map_by_log ? '' : ' (found by looking)'}, placed`;
			else if (c.track === 0) map = ` · ${c.map}: placing the map…`;
			else if (c.settings.mates > 0 && c.settings.blend < 100) map = mapsWait();
			return { dot: 'ok', title: c.active ? 'Minimap found, covered on stream' : 'Minimap found', sub: (c.active ? '' : 'This source isn’t in the program scene right now. ') + ring + fit + map };
		}
		if (c.seen === 0) return { dot: 'warn', title: 'Minimap not on screen', sub: 'Normal in menus, the shop and between rounds. The cover comes back by itself.' + tip };
		return { dot: 'off', title: 'Starting…', sub: ring };
	}

	function render() {
		const reachable = !gone;
		$('banner').hidden = reachable;
		if (!reachable) {
			$('banner').textContent = waitWhy === 'starting' ? 'OBS is starting. Reconnecting…'
				: waitWhy === 'switching' ? 'Loading the scene collection. Reconnecting…'
				: waitWhy === 'closing' ? 'OBS is closing. This page reconnects once it’s open again.'
				: waitWhy === 'key' ? 'This page is out of date. Open it again from OBS: Tools → Valorant Map Cover: Settings.'
				: Date.now() - gone > 15000 ? 'Can’t reach OBS. This page reconnects by itself once OBS is open.'
				: 'Can’t reach OBS. Reconnecting…';
		}
		if (!st) return;
		const covers = st.covers;
		$('version').textContent = 'Version ' + st.version;
		if (!covers.length) {
			$('app').hidden = true;
			$('power').hidden = true;
			$('pickWrap').hidden = true;
			$('empty').hidden = false;
			renderSources($('sourceList'));
			return;
		}
		$('empty').hidden = true;
		$('app').hidden = false;
		if (!cover()) sel = covers[0].uuid;
		if (location.hash.slice(1) !== encodeURIComponent(sel)) history.replaceState(null, '', '#' + encodeURIComponent(sel));
		store.set('sel', sel);
		if (builtFor !== sel) build();

		// which filter
		const pick = $('pick');
		$('pickWrap').hidden = covers.length < 2;
		const sig = covers.map((c) => c.uuid + c.name + c.parent).join('|');
		if (pick.dataset.sig !== sig) {
			pick.replaceChildren(...covers.map((c) => el('option', { value: c.uuid, text: `${c.name} — on ${c.parent}` })));
			pick.dataset.sig = sig;
		}
		pick.value = sel;

		const c = cover();
		// the switch
		$('power').hidden = false;
		$('power').classList.toggle('off', !c.enabled);
		if (!powerBusy) $('powerSwitch').checked = c.enabled;
		$('powerLabel').textContent = c.enabled ? 'Cover on' : 'Cover off';
		$('hotkey').innerHTML = hotkeyHtml(st.hotkey);
		$('hotkey').title = st.hotkey ? `${st.hotkey}: turns every Map Cover on or off. Change it in OBS → Settings → Hotkeys.` : 'Set one in OBS → Settings → Hotkeys: “Valorant Map Cover: on / off”.';

		// status
		const s = status(c);
		$('statusDot').className = 'status-dot ' + s.dot;
		$('statusTitle').textContent = s.title;
		$('statusSub').textContent = s.sub;
		const where = $('where');
		where.textContent = !c.enabled ? '' : c.active ? 'On stream' : c.showing ? 'Preview only' : '';
		where.className = 'chip' + (c.active && c.enabled ? ' live' : '');
		const ratio = c.width && c.height ? c.width / c.height : 16 / 9;
		const aw = $('aspectWarn');
		aw.hidden = Math.abs(ratio - 16 / 9) < 0.02;
		if (!aw.hidden) {
			const size = `“${c.parent}” is ${c.width}×${c.height}, not 16:9. Map Cover needs the whole game screen at 16:9 (any size). `;
			const kind = kindOf(c.parent_uuid);
			aw.textContent = size + (kind === 'window_capture' ? 'Turn on Client Area in this Window Capture’s properties, so the title bar and borders aren’t in the picture.'
				: kind === 'monitor_capture' ? 'On a display that isn’t 16:9, Map Cover may not find the minimap.'
				: 'Crop or resize in Valorant, not on the source.');
		}
		const fmt = (v) => (+v).toFixed(2).replace(/\.?0+$/, '');
		$('ringRead').innerHTML = `<span>Center <b>${fmt(c.settings.cx)}, ${fmt(c.settings.cy)}</b></span><span>Radius <b>${fmt(c.settings.radius)} px</b></span>` +
			(c.seen === 1 && c.fit >= 0 ? `<span>Fit <b>${Math.round(c.fit * 100)}%</b></span>` : '') + '<span class="muted">(at 1080p)</span>';
		if (!$('addMore').hidden) renderSources($('moreList'), closeMore);
		syncAll();
		noPicture();
	}

	function closeMore() { $('addMore').hidden = true; }
	$('addMoreOpen').addEventListener('click', () => {
		$('addMore').hidden = false;
		renderSources($('moreList'), closeMore);
		$('addMore').scrollIntoView({ behavior: 'smooth', block: 'nearest' });
	});
	$('addMoreClose').addEventListener('click', closeMore);

	// The sources Map Cover can go on, best first. It needs the whole game screen at 16:9, so captures
	// come first; sources that can't show the game (images, text, browser...) wait behind a button.
	const SOURCE_RANK = { game_capture: 0, window_capture: 1, monitor_capture: 2, ffmpeg_source: 4, vlc_source: 4 };
	const NOT_GAME = new Set(['image_source', 'color_source', 'text_gdiplus', 'text_ft2_source', 'browser_source', 'slideshow']);
	const rankOf = (s) => NOT_GAME.has(s.id) ? 5 : SOURCE_RANK[s.id] ?? 3;
	const SOURCE_HINT = {
		game_capture: 'Best: it captures only Valorant.',
		window_capture: 'Turn on Client Area in its properties, so the title bar isn’t in the picture.',
		monitor_capture: 'Works when Valorant runs full screen on this display.',
		dshow_input: 'For a capture card that shows the whole game screen. Not for a webcam.',
		ffmpeg_source: 'A recording: handy for trying the settings.',
		vlc_source: 'A recording: handy for trying the settings.',
	};
	const kindOf = (uuid) => (st.sources || []).find((s) => s.uuid === uuid)?.id || '';
	let showAll = false;

	function renderSources(box, after) {
		const list = (st.sources || []).filter((s) => !s.has).sort((a, b) => rankOf(a) - rankOf(b));
		const main = list.filter((s) => rankOf(s) < 5);
		const rest = list.filter((s) => rankOf(s) >= 5);
		const shown = showAll || !main.length ? list : main;
		const sig = shown.map((s) => s.uuid + s.name).join('|') + '/' + rest.length;
		if (box.dataset.sig === sig) return;
		box.dataset.sig = sig;
		if (!list.length) {
			box.replaceChildren(el('div', { class: 'src-none', text: st.covers.length ? 'Every video source already has Map Cover.' : 'No video sources in this scene collection yet.' }));
			return;
		}
		const best = list.find((s) => rankOf(s) <= 2);
		const rows = shown.map((s) => el('div', { class: 'src' + (s === best ? ' best' : '') },
			el('span', { class: 'src-kind', text: s.kind }),
			el('span', { class: 'src-main' },
				el('span', { class: 'src-name', text: s.name }),
				SOURCE_HINT[s.id] && el('span', { class: 'src-hint', text: SOURCE_HINT[s.id] })),
			el('button', { type: 'button', class: s === best ? 'primary' : '', text: 'Add Map Cover', onclick: (e) => add(s, e.currentTarget, after) })));
		if (rest.length && main.length) {
			rows.push(el('button', { type: 'button', class: 'ghost small src-more', text: showAll ? 'Show fewer' : `Show ${rest.length} more (images, text, browser…)`,
				onclick: () => { showAll = !showAll; renderSources(box, after); } }));
		}
		box.replaceChildren(...rows);
	}

	async function add(src, btn, after) {
		btn.disabled = true;
		btn.textContent = 'Adding…';
		try {
			const preset = PRESETS.find((p) => p.id === 'slight');
			const r = await post('action', { act: 'add', source: src.uuid, settings: preset.s });
			if (r.f) sel = r.f;
			if (after) after();
			toast(`Map Cover is on “${src.name}”, set to Slight blend. Try the presets.`);
			await refresh();
		} catch (e) {
			btn.disabled = false;
			btn.textContent = 'Add Map Cover';
			toast(`Couldn’t add it: ${e.message}`, 'err');
		}
	}

	// ------------------------------------------------------------------ the switch, picker, reset

	let powerBusy = false;
	$('powerSwitch').addEventListener('change', async (e) => {
		const on = e.target.checked;
		powerBusy = true;
		try {
			await post('action', { act: 'enable', f: sel, on });
			const c = cover();
			if (c) c.enabled = on;
			render();
		} catch (err) {
			toast(`Couldn’t switch it: ${err.message}`, 'err');
		}
		powerBusy = false;
		refresh();
	});
	$('pick').addEventListener('change', (e) => { sel = e.target.value; for (const k of Object.keys(local)) delete local[k]; render(); });
	window.addEventListener('hashchange', () => { const h = decodeURIComponent(location.hash.slice(1)); if (h && h !== sel) { sel = h; render(); } });

	let resetArm = 0;
	$('reset').addEventListener('click', async (e) => {
		const b = e.currentTarget;
		if (Date.now() - resetArm > 3000) {
			resetArm = Date.now();
			b.textContent = 'Click again to reset (the ring stays)';
			setTimeout(() => { if (Date.now() - resetArm >= 3000) b.textContent = 'Reset to defaults'; }, 3100);
			return;
		}
		resetArm = 0;
		b.textContent = 'Reset to defaults';
		try {
			await post('action', { act: 'reset', f: sel });
			for (const k of Object.keys(local)) delete local[k];
			toast('Back to the defaults.');
			refresh();
		} catch (err) {
			toast(`Couldn’t reset: ${err.message}`, 'err');
		}
	});

	// ------------------------------------------------------------------ the preview

	const view = $('view'), vctx = view.getContext('2d');
	let SNAP = 320;   // (the plugin's; read from each picture's size)
	const src = document.createElement('canvas');
	src.width = SNAP * 2;
	src.height = SNAP;
	const sctx = src.getContext('2d');
	let split = store.get('split', 0.5), havePicture = false, pictureAt = 0;

	function drawView() {
		const W = view.width, H = view.height;
		vctx.clearRect(0, 0, W, H);
		if (!havePicture) return;
		vctx.imageSmoothingEnabled = true;
		vctx.imageSmoothingQuality = 'high';
		vctx.drawImage(src, 0, 0, SNAP, SNAP, 0, 0, W, H);
		const x = Math.round(split * W);
		vctx.save();
		vctx.beginPath();
		vctx.rect(x, 0, W - x, H);
		vctx.clip();
		vctx.drawImage(src, SNAP, 0, SNAP, SNAP, 0, 0, W, H);
		vctx.restore();
		$('divider').style.left = split * 100 + '%';
		const cmp = $('compare');
		cmp.setAttribute('aria-valuenow', String(Math.round(split * 100)));
		cmp.querySelector('.cmp-label.left').style.opacity = split < 0.2 ? 0 : 1;
		cmp.querySelector('.cmp-label.right').style.opacity = split > 0.8 ? 0 : 1;
	}

	function noPicture() {
		const c = cover();
		const box = $('noPicture');
		const stale = !havePicture || Date.now() - pictureAt > 2500;
		$('compare').classList.toggle('blank', !!c && stale);
		if (!c || !stale) { box.hidden = true; return; }
		let title = 'Waiting for a picture…', sub = '';
		if (!c.enabled) { title = 'The cover is off'; sub = 'Nothing to show while it’s off. Turn it on at the top.'; }
		else if (c.age > 2.5) { title = 'Not drawing'; sub = `Show “${c.parent}” in a scene (or OBS’s preview) to see it here.`; }
		box.replaceChildren(...[el('b', { text: title }), sub && el('span', { text: sub })].filter(Boolean));
		box.hidden = false;
	}

	async function previewLoop() {
		for (;;) {
			const c = cover();
			if (document.hidden || !c || gone || !c.enabled) { noPicture(); await sleep(400); continue; }
			const t0 = performance.now();
			try {
				const r = await api('snapshot?f=' + encodeURIComponent(c.uuid));
				if (r.status === 200) {
					const buf = new Uint8ClampedArray(await r.arrayBuffer());
					const side = Math.round(Math.sqrt(buf.length / 8));
					if (side > 0 && buf.length === side * 2 * side * 4) {
						if (side !== SNAP) { SNAP = side; src.width = SNAP * 2; src.height = SNAP; }
						for (let i = 3; i < buf.length; i += 4) buf[i] = 255;
						sctx.putImageData(new ImageData(buf, SNAP * 2, SNAP), 0, 0);
						havePicture = true;
						pictureAt = Date.now();
						drawView();
					}
				}
			} catch { /* OBS gone: the state poll says so */ }
			noPicture();
			await sleep(Math.max(30, 110 - (performance.now() - t0)));
		}
	}

	(function compareDrag() {
		const cmp = $('compare');
		const at = (e) => { const r = cmp.getBoundingClientRect(); split = Math.min(1, Math.max(0, (e.clientX - r.left) / r.width)); drawView(); };
		cmp.addEventListener('pointerdown', (e) => { cmp.setPointerCapture(e.pointerId); at(e); });
		cmp.addEventListener('pointermove', (e) => { if (cmp.hasPointerCapture(e.pointerId)) at(e); });
		cmp.addEventListener('pointerup', () => store.set('split', split));
		cmp.addEventListener('dblclick', () => { split = 0.5; store.set('split', split); drawView(); });
		cmp.addEventListener('keydown', (e) => {
			const d = e.key === 'ArrowLeft' ? -0.05 : e.key === 'ArrowRight' ? 0.05 : 0;
			if (e.key === 'Home') split = 0; else if (e.key === 'End') split = 1; else if (d) split = Math.min(1, Math.max(0, split + d)); else return;
			e.preventDefault();
			store.set('split', split);
			drawView();
		});
		drawView();
	})();

	// ------------------------------------------------------------------ talking to OBS

	// The key in this address is an old one (OBS made a new one): ask OBS for this run's, once per
	// tab (/settings/open sends the page on with it). -> whether the page is on its way there.
	const REOPENED = 'mapcover-reopened';
	function reopen() {
		try {
			if (sessionStorage.getItem(REOPENED)) return false;
			sessionStorage.setItem(REOPENED, '1');
		} catch { return false; }
		location.replace('/settings/open' + location.hash);
		return true;
	}

	let waitWhy = '';   // OBS answers, but isn't ready: "starting" | "switching" | "closing"

	async function refresh() {
		waitWhy = '';
		try {
			const r = await api('state');
			if (r.status === 403) { if (reopen()) return; waitWhy = 'key'; gone = gone || Date.now(); render(); return; }
			if (!r.ok) {   // (503 while OBS starts, loads another scene collection or closes)
				let j = {};
				try { j = await r.json(); } catch { /* not json */ }
				waitWhy = j.error || '';
				throw new Error(waitWhy || r.statusText);
			}
			const s = await r.json();
			const had = st;
			st = s;
			waitWhy = '';
			try { sessionStorage.removeItem(REOPENED); } catch { /* no storage */ }
			if (gone) {
				// back after OBS couldn't be reached: if this page never loaded, load it all now;
				// else the Update card asks whether it's another OBS run, and reloads if so
				if (!had) { location.reload(); return; }
				window.MAPCOVER_UPDATE_RECHECK?.();
			}
			gone = 0;
			// what OBS has now replaces what was changed here, once it's caught up
			const c = cover();
			if (c) for (const [k, l] of Object.entries(local)) if (Date.now() - l.t > 2500 || c.settings[k] === l.v) delete local[k];
		} catch {
			if (!gone) gone = Date.now();
		}
		render();
	}

	async function stateLoop() {
		for (;;) {
			await refresh();
			await sleep(document.hidden ? 3000 : gone ? 1500 : 700);
		}
	}

	if (!KEY) {
		$('banner').hidden = false;
		$('banner').textContent = 'Open this page from OBS: Tools → Valorant Map Cover: Settings.';
		return;
	}
	stateLoop();
	previewLoop();
	document.addEventListener('visibilitychange', () => { if (!document.hidden) refresh(); });
})();

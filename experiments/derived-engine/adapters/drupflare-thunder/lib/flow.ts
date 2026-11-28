// the request sequence for the staged Drupal site, run by both transports (wasm driver and native php -S).
// send({ method, uri, post, cookies }) resolves to { status, headers (lower-case keys), setCookies, body }.
import { createHash } from 'node:crypto';

export const sha256 = (s) => createHash('sha256').update(s).digest('hex');

// values that change per request or per run, not per code path
export function normalise(body) {
	return body
		.replace(/name="form_build_id" value="[^"]*"/g, 'name="form_build_id" value="X"')
		.replace(/name="form_token" value="[^"]*"/g, 'name="form_token" value="X"')
		.replace(/"theme_token":"[^"]*"/g, '"theme_token":"X"')
		.replace(/js-view-dom-id-[0-9a-f]{64}/g, 'js-view-dom-id-X')
		.replace(/data-drupal-selector="form-[a-z0-9_-]+"/g, 'data-drupal-selector="form-X"')
		.replace(/(\\?\/)user(\\?\/)logout\?token=[A-Za-z0-9_-]+/g, '$1user$2logout?token=X')
		.replace(/token=[A-Za-z0-9_-]{43}\b/g, 'token=X')
		.replace(/(admin-toolbar__scroll-wrapper-|navigation-link--(?:[a-z0-9_-]+?-)?)\d+/g, '$1N')
		.replace(/"ajaxPageState":\{[^}]*\}/g, 'AJAX')
		.replace(/<meta name="Generator"[^>]*>/g, '')
		.replace(/"permissionsHash":"[^"]*"/g, '"permissionsHash":"X"')
		.replace(
			/name="autosave_form_session_id" value="[^"]*"/g,
			'name="autosave_form_session_id" value="X"'
		)
		.replace(/data-contextual-token="[^"]*"/g, 'data-contextual-token="X"')
		.replace(/"(datePublished|dateModified)": "[^"]*"/g, '"$1": "X"')
		.replace(/\s+$/g, '');
}

const field = (html, name) => {
	const m = html.match(new RegExp(`name="${name}" value="([^"]*)"`));
	return m ? m[1] : null;
};

// the performance page holds two forms, so a field is read from the form that carries the form id
const formField = (html, formId, name) => {
	const at = html.indexOf(`name="form_id" value="${formId}"`);
	if (at < 0) return null;
	const block = html.slice(html.lastIndexOf('<form', at), html.indexOf('</form>', at));
	return field(block, name);
};

const jar = (setCookies, into = {}) => {
	for (const c of setCookies) into[c.slice(0, c.indexOf('='))] = c.slice(c.indexOf('=') + 1);
	return into;
};

// users: { tester, admin } passwords for folio_tester and folio_admin; boundary(name) runs after each group
export async function runFlow(send, { users, boundary = () => {} }) {
	const lines = [];
	let requests = 0;
	const call = async (args) => {
		requests++;
		return send(args);
	};
	const record = (id, r) => {
		lines.push(
			`${id}\t${r.status}\t${r.headers.location ?? '-'}\t${sha256(normalise(r.body))}`
		);
		return r;
	};
	const login = async (name, pass) => {
		const form = record(`login-form-${name}`, await call({ uri: '/user/login' }));
		const cookies = jar(form.setCookies);
		const r = record(
			`login-${name}`,
			await call({
				method: 'POST',
				uri: '/user/login',
				cookies,
				post: {
					name,
					pass,
					form_build_id: field(form.body, 'form_build_id'),
					form_id: 'user_login_form',
					op: 'Log in'
				}
			})
		);
		return jar(r.setCookies, cookies);
	};

	record('anon-render', await call({ uri: '/' }));
	boundary('anon-render');

	const tester = await login('folio_tester', users.tester);
	record('auth-render', await call({ uri: '/user/2', cookies: tester }));
	boundary('auth-render');

	const admin = await login('folio_admin', users.admin);
	const siteForm = record(
		'admin-form',
		await call({ uri: '/admin/config/system/site-information', cookies: admin })
	);
	record(
		'admin-submit',
		await call({
			method: 'POST',
			uri: '/admin/config/system/site-information',
			cookies: admin,
			post: {
				form_build_id: field(siteForm.body, 'form_build_id'),
				form_token: field(siteForm.body, 'form_token'),
				form_id: 'system_site_information_settings',
				site_name: 'Folio-Stage-Renamed',
				site_mail: 'site@example.invalid',
				op: 'Save configuration'
			}
		})
	);
	boundary('admin-op');

	const perf = record(
		'cache-form',
		await call({ uri: '/admin/config/development/performance', cookies: admin })
	);
	record(
		'cache-clear',
		await call({
			method: 'POST',
			uri: '/admin/config/development/performance',
			cookies: admin,
			post: {
				form_build_id: formField(perf.body, 'system_performance_settings', 'form_build_id'),
				form_token: formField(perf.body, 'system_performance_settings', 'form_token'),
				form_id: 'system_performance_settings',
				op: 'Clear all caches'
			}
		})
	);
	record('after-cache-clear', await call({ uri: '/' }));
	boundary('cache-clear');

	const addForm = record(
		'content-form',
		await call({ uri: '/node/add/article', cookies: admin })
	);
	const write = record(
		'content-write',
		await call({
			method: 'POST',
			uri: '/node/add/article',
			cookies: admin,
			post: {
				form_build_id: field(addForm.body, 'form_build_id'),
				form_token: field(addForm.body, 'form_token'),
				form_id: 'node_article_form',
				'title[0][value]': 'Folio stage article',
				'field_seo_title[0][value]': 'Folio stage article',
				field_channel: '1',
				'body[0][value]': '<p>Staged body text.</p>',
				'body[0][format]': 'basic_html',
				'status[value]': '1',
				'promote[value]': '1',
				op: 'Save as'
			}
		})
	);
	const at = write.headers.location
		? new URL(write.headers.location, 'http://localhost').pathname
		: '/node/1';
	record('content-read-back', await call({ uri: at, cookies: admin }));
	boundary('content-write');

	return { lines, requests };
}

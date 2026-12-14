'use strict';
const $ = id => document.getElementById(id);
const pages = Array.from(document.querySelectorAll('[data-page]'));
let session = null;

function element(tag, text) {
    const node = document.createElement(tag);
    if (text !== undefined) node.textContent = text;
    return node;
}

function showNotice(text, error = false) {
    $('notice').textContent = text;
    $('notice').className = error ? 'error' : '';
}

async function api(active, name, options = {}) {
    const response = await fetch('/admin/' + name, {
        ...options, cache: 'no-store', redirect: 'error',
        headers: {...options.headers, Authorization: 'Bearer ' + active.key}
    });
    if (!response.ok) {
        const data = await response.json().catch(() => ({}));
        const error = new Error(data.error?.code || data.code || 'HTTP ' + response.status);
        error.status = response.status;
        throw error;
    }
    return name === 'metrics' ? response.text() : response.json();
}

function showPairs(id, data) {
    $(id).replaceChildren(...Object.entries(data).map(([name, value]) => {
        const pair = element('div');
        pair.append(element('dt', name), element('dd', value ?? '不可用'));
        return pair;
    }));
}

function showRows(id, fields, rows) {
    const pane = $(id);
    if (!rows.length) {
        pane.replaceChildren(element('p', '未配置或没有记录'));
        return;
    }
    const table = element('table');
    const head = element('tr');
    head.append(...fields.map(name => element('th', name)));
    table.createTHead().append(head);
    const body = table.createTBody();
    for (const row of rows) {
        const tr = body.insertRow();
        for (const field of fields) {
            const value = row[field];
            tr.insertCell().textContent = value == null ? '—' :
                (typeof value === 'object' ? JSON.stringify(value) : String(value));
        }
    }
    pane.className = 'scroll';
    pane.replaceChildren(table);
}

function navigate(page) {
    for (const button of pages) {
        const selected = button.dataset.page === page;
        $(button.dataset.page).hidden = !selected;
        if (selected) button.setAttribute('aria-current', 'page');
        else button.removeAttribute('aria-current');
    }
}

function disconnect() {
    session = null;
    $('workspace').hidden = true;
    $('login').hidden = false;
    for (const id of ['stats', 'instances', 'quotas', 'models', 'upstreams', 'agents', 'change']) {
        $(id).replaceChildren();
    }
    for (const id of ['audits', 'usage', 'metric-text']) $(id).textContent = '尚未查询';
    $('edit').reset();
}

async function refresh(active, reload = false) {
    if (active.busy) return;
    active.busy = true;
    try {
        const status = await api(active, 'status');
        if (active !== session) return;
        if (reload || active.version !== status.version) {
            const published = await api(active, 'config');
            if (active !== session) return;
            active.version = published.version;
            const c = published.configuration;
            showRows('models', ['name', 'enabled'], c.models);
            showRows('upstreams', ['name', 'model', 'served_model', 'base_url', 'weight', 'enabled'], c.upstreams);
            showRows('agents', ['agent_id', 'models', 'traffic_class', 'limits', 'enabled'], c.agents);
            showPairs('quotas', {'全局 RPM': c.rpm_limit, '全局 TPM': c.tpm_limit,
                '全局并发上限': c.max_concurrency, '离线独立 TPM 上限': status.traffic.batch_tpm_limit});
        }
        showPairs('stats', {'本机配置版本': status.version, '处理中请求': status.active_requests,
            '活跃流': status.streaming_requests, '本机持有租约': status.traffic.active_leases,
            'TPM 拒绝累计': status.traffic.tpm_limited_total, '续租失败累计': status.traffic.lease_renew_failed_total});
        showRows('instances', ['name', 'model', 'enabled', 'healthy', 'circuit', 'failures'], status.upstreams);
        $('workspace').hidden = false;
        $('login').hidden = true;
        showNotice('已连接 · ' + new Date().toLocaleTimeString());
    } catch (error) {
        if (active !== session) return;
        if (error.status === 401) disconnect();
        showNotice('无法刷新：' + error.message, true);
    } finally {
        active.busy = false;
    }
}

$('login').onsubmit = event => {
    event.preventDefault();
    session = {key: $('key').value, version: null, busy: false};
    $('key').value = '';
    refresh(session, true);
};
$('logout').onclick = () => { disconnect(); showNotice('已断开'); };
for (const button of pages) button.onclick = () => navigate(button.dataset.page);
navigate('overview');

$('load-records').onclick = async () => {
    const active = session;
    await Promise.all(['audits', 'usage'].map(async name => {
        try {
            const result = await api(active, name + '?limit=50');
            if (active === session) $(name).textContent = result.data.length ? JSON.stringify(result.data, null, 2) : '无记录';
        } catch (error) {
            if (active === session) $(name).textContent = '不可用：' + error.message;
        }
    }));
};
$('load-metrics').onclick = async () => {
    const active = session;
    try {
        const text = await api(active, 'metrics');
        if (active === session) $('metric-text').textContent = text;
    } catch (error) {
        if (active === session) $('metric-text').textContent = '不可用：' + error.message;
    }
};
$('edit').oninput = () => {
    if (session && session.editVersion === undefined) session.editVersion = session.version;
};
$('edit').onsubmit = async event => {
    event.preventDefault();
    const active = session;
    if (!active || active.version === null) return;
    $('save').disabled = true;
    try {
        let path = $('collection').value;
        let method = $('operation').value;
        if (path === 'limits') { path = 'config'; method = 'PUT'; }
        else if (method !== 'POST') {
            const id = $('identifier').value.trim();
            if (!/^[a-zA-Z0-9_.:-]+$/.test(id)) throw new Error('此表单仅支持不含斜线的 ID');
            path += '/' + id;
        }
        const value = method === 'DELETE' ? undefined : JSON.parse($('payload').value);
        if (value !== undefined && (!value || typeof value !== 'object' || Array.isArray(value))) {
            throw new Error('配置字段必须是 JSON 对象');
        }
        if (path === 'config' && Object.keys(value).some(key => !['rpm_limit', 'tpm_limit', 'max_concurrency'].includes(key))) {
            throw new Error('全局配额仅接受 rpm_limit、tpm_limit 和 max_concurrency');
        }
        const body = value === undefined ? undefined : JSON.stringify(value);
        const result = await api(active, path, {method, body, headers: {'If-Match': String(active.editVersion ?? active.version),
            'Content-Type': 'application/json'}});
        if (active !== session) return;
        delete active.editVersion;
        $('edit').reset();
        $('change').textContent = '提交成功：版本 ' + result.version + (result.persistent ? '' : '（未跨重启持久化）');
        await refresh(active, true);
    } catch (error) {
        if (active !== session) return;
        $('change').textContent = '未确认提交：' + error.message + '。请刷新核对后再操作。';
        if (error.status === 409) {
            delete active.editVersion;
            $('edit').reset();
            await refresh(active, true);
        }
    } finally {
        $('save').disabled = false;
    }
};
setInterval(() => { if (session && !document.hidden) refresh(session); }, 5000);

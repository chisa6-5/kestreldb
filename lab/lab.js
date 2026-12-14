'use strict';

const $ = id => document.getElementById(id);
const requested = new URLSearchParams(location.search).get('lang');
let zh = requested ? requested.startsWith('zh') : navigator.language.startsWith('zh');
const t = (en, cn) => zh ? cn : en;
const number = value => value.toLocaleString('en-US');
const size = n => n < 1024 ? n + ' B' : (n / 1024).toFixed(1) + ' KiB';
const key = id => String(id).padStart(4, '0');
const fileNo = n => '#' + String(n).padStart(3, '0');
const percent = n => 100 * n / 1000 + '%';
const paths = {
  levels: 'M3 6h13M8 12h13M3 18h18',
  reset: 'M4 10a8 8 0 1 1 1.7 7M4 4v6h6',
  enter: 'M20 5v9H4m5-5-5 5 5 5',
  plus: 'M5 12h14M12 5v14',
  flush: 'M12 3v12m-5-5 5 5 5-5M4 16v4h16v-4',
  compact: 'M4 4h6l5 8h6M4 20h6l5-8M4 12h5',
  pulse: 'M2 12h5l3-8 4 16 3-8h5',
  pin: 'M7 4h10l-1 8 3 3H5l3-3L7 4M12 15v6',
  info: 'M12 11v5m0-9v.5M21 12a9 9 0 1 1-18 0 9 9 0 1 1 18 0',
  search: 'M16 16l5 5M18 10.5a7.5 7.5 0 1 1-15 0 7.5 7.5 0 1 1 15 0',
  edit: 'M4 15 16 3l5 5L9 20H4zM13 6l5 5',
  wal: 'M4 4h16v16H4zM8 8h8M8 12h8M8 16h3'
};
const icon = name => `<svg class="icon" aria-hidden="true" viewBox="0 0 24 24"><path d="${paths[name]}"/></svg>`;
let engine, data, trial, selected = 420, historical = false, timer;

function notify(text) {
  clearTimeout(timer);
  $('message').textContent = text;
  $('message').classList.add('show');
  timer = setTimeout(() => $('message').classList.remove('show'), 3000);
}

function shell() {
  const recovery = location.hash === '#wal';
  document.documentElement.lang = zh ? 'zh-CN' : 'en';
  $('language').textContent = t('中文', 'EN');
  $('tabs').innerHTML = `<a href="#map" ${!recovery ? 'aria-current="page"' : ''}>${icon('levels')}${t('LSM explorer', '存储分层')}</a>
    <a href="#wal" ${recovery ? 'aria-current="page"' : ''}>${icon('wal')}${t('WAL recovery', '日志恢复')}</a>`;
  $('note').textContent = t('C++20 in this tab  ·  In-memory filesystem  ·  Reload to start over',
    'C++20 在当前标签页运行  ·  文件存于内存  ·  刷新即重置');
  $('docs').textContent = t('Storage format ↗', '存储格式 ↗');
  $('explorer').hidden = recovery || !data;
  $('recovery').hidden = !recovery || !data;
  if (!data) return;
  if (recovery) {
    if (!trial) trial = engine.recover(48000);
    renderTrial();
  } else {
    renderExplorer();
  }
}

function run(op, id = selected, value = '', past = historical) {
  const next = engine.run(op, id, value, past);
  if (next.error) return notify(next.error);
  const previous = data;
  data = next;
  selected = id;
  historical = !!next.pinned && past;
  renderExplorer();
  if (op === 'compact') {
    const dropped = next.dropped - previous.dropped;
    notify(t('Compacted one level. Dropped versions: ', '已完成一轮压实，回收版本数为 ') + dropped);
  } else if (op === 'flush') {
    notify(t('Flushed to L0. The active WAL is now empty.', '已刷盘至 L0，当前日志已清空。'));
  } else if (op === 'batch') {
    notify(t('Wrote 64 readings to the MemTable.', '已向内存表写入 64 条数据。'));
  } else if (op === 'reset') {
    notify(t('Sample restored.', '已重置示例。'));
  } else if (op === 'put' || op === 'delete') {
    notify((op === 'put' ? t('Value written', '已写入') : t('Tombstone written','已写入删除标记')) +
      ' · sensor/' + key(id) + ' @' + data.sequence);
  }
}

// Keep labels away from the cursor, including very narrow files after compaction.
function placeLabels() {
  const ticks = document.querySelector('.ticks');
  if (!ticks || !$('explorer').offsetWidth) return;
  const cursor = ticks.getBoundingClientRect().left + ticks.clientWidth * (selected + .5) / 1000;
  document.querySelectorAll('.file').forEach(file => {
    const box = file.getBoundingClientRect();
    const label = file.querySelector('span');
    const bytes = file.querySelector('em');
    const closeLeft = cursor > box.left - 1 && cursor < box.left + 54;
    const closeRight = cursor > box.right - 76 && cursor < box.right + 1;
    file.style.justifyContent = closeLeft ? 'flex-end' : 'space-between';
    label.style.visibility = closeLeft && box.right - cursor < 49 ? 'hidden' : '';
    if (bytes) bytes.hidden = closeLeft || closeRight;
  });
}

window.addEventListener('resize', placeLabels);
function renderExplorer() {
  const focus = document.activeElement.id;
  const d = data;
  const bytes = d.files.reduce((n, f) => n + f.bytes, 0);
  const level = d.files.some(f => f.level === 0) ? 0 : 1;
  const canCompact = d.files.some(f => f.level === level);
  const metrics = [
    [t('Sequence', '序列号'), number(d.sequence)],
    [t('Active WAL', '当前日志'), size(d.wal)],
    [t('SSTables', '数据表'), d.files.length],
    [t('Table size', '文件总量'), size(bytes)],
    [t('Compactions', '压实次数'), d.compactions],
    [t('Versions dropped', '回收版本'), number(d.dropped)]
  ];
  $('explorer').innerHTML = `
    <div class="metrics">${metrics.map(([label, v]) =>
      `<div><span>${label}</span><strong>${v}</strong></div>`).join('')}</div>
    <div class="workbench">
      <div class="left">
        <section class="panel map">
          <div class="panel-head">
            <h1>${t('Storage map','存储分布')}</h1>
            <div class="actions">
              <button id="batch">${icon('plus')}${t('Write 64','写入 64 条')}</button>
              <button id="flush" ${!d.entries ? 'disabled' : ''}>${icon('flush')}${t('Flush','刷盘')}</button>
              <button id="compact" ${!canCompact ? 'disabled' : ''}>${icon('compact')}${t('Compact','压实')}${canCompact ? ' L' + level : ''}</button>
              <button class="square" id="reset" aria-label="${t('Reset sample','重置示例')}" title="${t('Reset sample','重置示例')}">${icon('reset')}</button>
            </div>
          </div>
          <div id="map-container">${renderMap()}</div>
          <div class="legend">
            <span><i class="dot hit"></i>${t('Matched', '命中')}</span>
            <span><i class="dot excluded"></i>${t('Bloom reject', 'Bloom 排除')}</span>
            <span class="hint">${t('Select a file to trace its first key', '点选文件，追踪它的首个键')}</span>
          </div>
        </section>
        <section class="panel editor">
          <div class="row">
            <h2>${icon('edit')}${t('Edit key', '编辑键')} <code>sensor/${key(selected)}</code></h2>
            <small>${t('Writes update the latest version', '写入始终更新最新版本')}</small>
          </div>
          <form id="edit">
            <input id="value" maxlength="64" aria-label="${t('New value','新值')}" placeholder="${t('Enter a value','输入新值')}" autocomplete="off">
            <button type="submit">Put</button>
            <button id="delete" class="danger" type="button">Delete</button>
          </form>
          <div class="pin-row">
            ${icon('pin')}<span>${d.pinned ? t('Snapshot pinned at ', '快照已固定在 ') + '#' + number(d.pinned) : t('No snapshot pinned','没有活动快照')}</span>
            <button id="pin" class="link">${d.pinned ? t('Replace', '替换快照') : t('Pin snapshot', '固定快照')}</button>
            ${d.pinned ? `<button id="release" class="link">${t('Release', '释放')}</button>` : ''}
          </div>
        </section>
      </div>
      <section class="panel reader">
        <div class="row"><h2>${icon('search')}${t('Read trace', '读取路径')}</h2><code class="muted">GET</code></div>
        <form id="lookup">
          <label><span>sensor/</span><input id="id" type="text" required inputmode="numeric" pattern="[0-9]{1,3}|0[0-9]{3}" autocomplete="off" maxlength="4"
            aria-label="${t('Sensor ID 0000 to 0999','传感器编号 0000 至 0999')}" value="${key(selected)}"></label>
          <button class="primary" type="submit">${t('Trace', '追踪')} ${icon('enter')}</button>
        </form>
        <div class="presets">
          ${[420,421,612,202].map((n,i)=>`<button class="link ${selected===n?'chosen':''}" data-key="${n}">${key(n)} · ${[t('Base','底层'),t('Gap','空缺'),t('Del','删除'),t('MVCC','多版本')][i]}</button>`).join('')}
        </div>
        <div class="switch">
          <button id="latest" aria-pressed="${!historical}">${t('Latest', '最新')} · ${d.sequence}</button>
          <button id="past" aria-pressed="${historical}" ${d.pinned ? '' : 'disabled'}>${t('Snapshot', '快照')}${d.pinned ? ' · '+ d.pinned : ''}</button>
        </div>
        <div class="result ${d.found ? 'found' : ''}">
          <span class="eyebrow">${d.found ? t('Value','读取结果') : t('Not found','未找到')}</span>
          <strong id="result-value" aria-live="polite"></strong>
          <div id="origin"></div>
        </div>
        <div class="path-title"><h3>${t('Lookup path','查询顺序')}</h3><small>${d.probes.length} ${t('probes', '次探测')}</small></div>
        <ol class="trace">${d.probes.map(probeRow).join('')}</ol>
        <div class="trace-note">${icon('info')}<span>${readNote()}</span></div>
      </section>
    </div>`;
  const last = d.probes.at(-1);
  $('result-value').textContent = d.found ? d.value || '""' :
    last.result === 'tombstone' ? t('Tombstone', '删除标记') : t('No match', '无可见版本');
  $('origin').textContent = last.sequence ? sourceName(last) + '  ·  ' + t('version ', '版本 ') + '#' + last.sequence :
    t('No visible value at ', '查询序列号 ') + '#' + d.asOf;
  $('value').value = d.found ? d.value : '';
  placeLabels();
  if (focus && $(focus) && $('explorer').contains($(focus))) {
    $(focus).focus({preventScroll: true});
  }
  $('id').onfocus = e => e.target.select();
  if (focus === 'id') $('id').select();
  $('lookup').onsubmit = e => {
    e.preventDefault();
    run('get', Number($('id').value));
  };
  $('explorer').querySelectorAll('[data-key]').forEach(button => {
    button.onclick = () => run('get', Number(button.dataset.key));
  });
  $('edit').onsubmit = e => {
    e.preventDefault();
    run('put', selected, $('value').value, false);
  };
  $('delete').onclick = () => run('delete', selected, '', false);
  $('latest').onclick = () => run('get', selected, '', false);
  $('past').onclick = () => run('get', selected, '', true);
  $('pin').onclick = () => run('pin', selected, '', true);
  if (d.pinned) $('release').onclick = () => run('release', selected, '', false);
  $('batch').onclick = () => run('batch', selected, '', false);
  $('flush').onclick = () => run('flush');
  $('compact').onclick = () => run('compact');
  $('reset').onclick = () => run('reset', 420, '', false);
}

function sourceName(p) {
  return p.level === -1 ? 'MemTable' : 'L' + p.level + '  ' + fileNo(p.file);
}

function probeRow(p) {
  let label = {
    'miss': t('Miss','未命中'), 'bloom-reject': t('Bloom reject','Bloom 排除'),
    'tombstone': t('Tombstone','删除标记'), 'value': t('Found','命中')
  }[p.result];
  if (p.block === 'file') label += t(' · File',' · 文件');
  if (p.block === 'cache') label += t(' · Cache',' · 缓存');
  return `<li class="${p.result}"><span>${sourceName(p)}</span><b>${label}</b></li>`;
}

function readNote() {
  const p = data.probes.at(-1);
  if (p.result === 'tombstone' && (!data.pinned || historical)) {
    return t('A visible delete ends this read, even if older files still contain the value.',
      '读到可见的删除标记后停止查询，即使旧文件仍保留着过去的值。');
  }
  if (p.result === 'tombstone') return t('A visible delete ends this read. Switch to the pinned snapshot to check an earlier version.',
    '读到删除标记后立即停止查询。切换到已固定的快照，可以查看当时的版本。');
  if (p.block === 'cache') return t('The block cache served this read at offset ', '本次读取命中块缓存，块偏移量为 ') + p.offset + t(' B.', ' B。');
  if (p.block === 'file') return t('Read a data block at offset ', '读取数据块，文件偏移量为 ') + p.offset + t(' B. Trace again to see the cache hit.', ' B。再次追踪，观察缓存命中。');
  if (data.found) return t('The active MemTable served this read. Flush to move these writes into L0.', '当前读取命中内存表。点击刷盘，将写入移至 L0。');
  return t('Files outside this key’s range are skipped. A Bloom rejection saves a data block lookup.', '先跳过范围外的文件。Bloom 过滤器每排除一张表，就少查一个数据块。');
}

function renderMap() {
  const d = data;
  const x = percent(selected + .5);
  const ruler = [0, 200, 400, 600, 800, 999].map(i =>
    Math.abs(i - selected) < 85 ? '' : `<span style="left:${percent(i)}">${key(i)}</span>`).join('');
  const marker = probe => {
    if (!probe || probe.result === 'miss') return '';
    const accepted = probe.result !== 'bloom-reject';
    return `<i class="dot ${accepted ? 'hit' : 'excluded'}" style="left:${x}"></i>`;
  };
  function track(file) {
    const p = d.probes.find(item => item.file === file.file);
    const span = file.hi - file.lo + 1;
    const match = p && p.sequence;
    const title = fileNo(file.file) + ' · ' + key(file.lo) + '–' + key(file.hi) + ' · ' + number(file.bytes) + ' B';
    return `<button title="${title}" aria-label="${title}" data-key="${file.lo}"
      class="file ${match ? 'matched' : ''} ${span < 105 ? 'short' : ''}"
      style="left:${percent(file.lo)};width:${percent(span)}">
      <span>${fileNo(file.file)}</span>${span >= 245 ? `<em>${size(file.bytes)}</em>` : ''}
    </button>${marker(p)}`;
  }
  function level(l) {
    const files = d.files.filter(f => f.level === l);
    const rows = l === 0 && files.length ? [...files].reverse().map(f => [f]) : [files];
    return `<div class="map-row l${l}">
      <div class="y-label"><b>L${l}</b><small>${files.length} ${t(files.length === 1 ? 'file' : 'files','个文件')}</small></div>
      <div class="tracks">${rows.map(group => `<div class="track">${group.map(track).join('')}</div>`).join('')}</div>
    </div>`;
  }
  const bars = new Map();
  d.writes.forEach(i => bars.set(i, (bars.get(i) || 0) + 1));
  return `<div class="chart" style="--cursor:${x}">
    <div class="map-row ruler"><div class="y-label">${t('Key ID','键编号')}</div>
      <div class="ticks">${ruler}<b style="left:clamp(20px,${x},100% - 20px)">${key(selected)}</b></div>
    </div>
    <div class="plane">
      <div class="grid"></div>
      <div class="map-row mem">
        <div class="y-label"><b>MemTable</b><small>${d.entries} ${t('ops', '条操作')}</small></div>
        <div class="track writes">${Array.from(bars, ([id,n]) => `<i style="left:${percent(id)};height:${Math.min(100, 32 + 36*n)}%"></i>`).join('')}${marker(d.probes[0])}</div>
      </div>
      ${[0,1,2].map(level).join('')}
    </div>
  </div>`;
}

function renderTrial() {
  if (trial.error) return notify(trial.error);
  $('recovery').innerHTML = `
    <div class="intro">
      <h1>${t('Cut the write-ahead log', '截断预写日志')}</h1>
      <p>${t('One saved value, then three updates in a single batch. How many survive a partial write?',
        '先保存一个初始值，再将三次更新写入同一批次。如果只写完部分日志，能恢复几条更新？')}</p>
    </div>
    <div class="workbench trial">
      <section class="panel experiment">
        <div class="row"><h2>${icon('wal')}000002.wal</h2><small>${number(trial.total)} B</small></div>
        <div class="records">
          <div><small>${t('Complete record','完整记录')} · #1</small><code>mode = standby</code></div>
          <div><small>WriteBatch · #2–4</small><code>mode = active</code><code>sample = 80,000 B</code><code>commit = yes</code></div>
        </div>
        <div class="cut-diagram">
          <div class="blocks">${['FIRST','MIDDLE','LAST'].map((type,i) =>
            `<div style="width:${Math.min(32768,trial.total-i*32768)/trial.total*100}%"><i></i><b>${type}</b></div>`).join('')}</div>
          <div class="labels"><span>0</span><span>32 KiB</span><span>64 KiB</span></div>
          <input id="cut" type="range" min="${trial.prefix}" max="${trial.total}" step="1" value="${trial.cut}" aria-label="${t('Bytes retained','保留字节数')}">
        </div>
        <div class="row retain">
          <label for="bytes">${t('Bytes retained','保留字节数')}</label>
          <input id="bytes" type="number" min="${trial.prefix}" max="${trial.total}" step="1" value="${trial.cut}">
        </div>
        <div class="cuts">
          <button data-cut="32768">32 KiB</button>
          <button data-cut="48000">${t('Mid-write','写入中断')}</button>
          <button data-cut="${trial.total-1}">${t('1 byte short','少 1 字节')}</button>
          <button data-cut="${trial.total}">${t('Complete log','完整日志')}</button>
        </div>
        <p class="detail">${t('Drag to truncate the virtual file. Each change rebuilds the WAL in an isolated directory, cuts it at the chosen byte and reopens the database. The first 33 bytes stay intact.',
          '拖动滑块，改变虚拟文件的截断位置。每次调整都会在独立目录重建日志、截断文件，并重新打开数据库。前 33 个字节始终保留。')}</p>
      </section>
      <section class="panel reader">
        <div class="row"><h2>${icon('pulse')}${t('Recovered state','恢复结果')}</h2></div>
        <div class="result" aria-live="polite" id="outcome"></div>
        <dl id="recovered"></dl>
        <div class="trace-note">${icon('info')}<span>${t('The batch spans three fragments. Recovery needs the last fragment and a valid CRC32C for every fragment before any of its keys become visible.',
          '该批次横跨三个分片。只有读到最后一个分片且每片都通过 CRC32C 校验，整批更新才会可见。')}</span></div>
      </section>
    </div>`;
  const cut = n => {
    if (!Number.isInteger(n) || n < trial.prefix || n > trial.total) {
      $('bytes').value = trial.cut;
      return;
    }
    const result = engine.recover(n);
    if (result.error) return notify(result.error);
    trial = result;
    updateTrial();
  };
  $('cut').oninput = e => cut(e.target.valueAsNumber);
  $('bytes').onchange = e => cut(e.target.valueAsNumber);
  $('bytes').onkeydown = e => { if (e.key === 'Enter') e.target.blur(); };
  document.querySelectorAll('[data-cut]').forEach(b => b.onclick = () => cut(+b.dataset.cut));
  updateTrial();
}

function updateTrial() {
  const { total, cut, sequence, mode, payload, commit } = trial;
  $('cut').value = $('bytes').value = cut;
  const done = sequence === 4 && commit === 'yes' && payload === 80000 && mode === 'active';
  const none = sequence === 1 && !commit && !payload && mode === 'standby';
  document.querySelector('.cut-diagram').style.setProperty('--cut', 100*cut/total + '%');
  document.querySelectorAll('[data-cut]').forEach(b => b.setAttribute('aria-pressed', +b.dataset.cut === cut));
  $('outcome').classList.toggle('found', done);
  $('outcome').innerHTML = `<span class="eyebrow">${t('Recovered updates', '恢复的更新')}</span>
    <strong>${done ? '3 / 3' : none ? '0 / 3' : t('Mismatch', '不一致')}</strong>
    <div>${done ? t('Batch replayed', '整批已回放') : none ? t('Incomplete batch discarded', '跳过不完整批次') : t('Inspect the keys below', '请检查各键')}</div>`;
  const rows = [['sequence', '#' + sequence], ['mode', mode], ['sample', payload ? number(payload) + ' B' : '∅'], ['commit', commit || '∅']];
  $('recovered').innerHTML = rows.map(([k,v]) => `<div><dt>${k}</dt><dd>${v}</dd></div>`).join('');
}

$('language').onclick = () => { zh = !zh; shell(); };
window.addEventListener('hashchange', shell);
shell();
createKestrel().then(module => {
  engine = module;
  data = engine.run('reset', selected, '', false);
  if (data.error) throw new Error(data.error);
  $('boot').hidden = true;
  document.querySelector('.runtime').classList.add('ready');
  shell();
}).catch(error => {
  $('boot').hidden = false;
  $('boot').textContent = t('Could not start the engine. ', '引擎启动失败。') + error.message;
});

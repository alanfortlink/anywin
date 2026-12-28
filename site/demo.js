// The launcher on the page: example computers and apps, nothing real behind it.
(() => {
  const $ = id => document.getElementById(id)
  const term = '<b>studio ~/render</b> $ make -j16\n<i>✓</i> 214 files built in 9.2 s\n<b>studio ~/render</b> $ ./render scene.blend\nframe 118 of 240   <i>████████░░░░░░░░</i>  49%\n'
  const apps = [
    { name: 'Terminal', on: 'studio', c: '#30364a', kind: 'term', open: 'make -j16' },
    { name: 'Browser', on: 'studio', c: '#3b82f6', kind: 'page', open: 'Build dashboard' },
    { name: 'Blender', on: 'studio', c: '#e87d2f', kind: 'shots' },
    { name: 'Files', on: 'studio', c: '#4c8dff', kind: 'shots' },
    { name: 'Text Editor', on: 'studio', c: '#7c5cff', kind: 'page' },
    { name: 'Photos', on: 'MacBook', c: '#d9579b', kind: 'shots', open: 'Summer' },
    { name: 'Notes', on: 'MacBook', c: '#c9971c', kind: 'page' },
    { name: 'Music', on: 'MacBook', c: '#e5484d', kind: 'shots' },
    { name: 'Calendar', on: 'MacBook', c: '#2f9e6e', kind: 'page' },
  ]
  const looks = {
    term: `<div class="term">${term}</div>`,
    page: '<div class="page"><b></b><p></p><p></p><p class="half"></p><p></p><p></p><p></p><p class="half"></p></div>',
    shots: `<div class="shots">${[0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11].map(n => `<i style="--n:${n % 7}"></i>`).join('')}</div>`,
  }
  const icon = a => `<span class="ico" style="background:${a.c}" aria-hidden="true">${a.name[0]}</span>`
  let on = '', at = 0, rows = []

  function draw() {
    const q = $('q').value.trim().toLowerCase()
    const fits = (a, t) => (!on || a.on === on) && (t + ' ' + a.name).toLowerCase().includes(q)
    const open = apps.filter(a => a.open && fits(a, a.open)).map(a => ({ a, title: a.open }))
    const all = apps.filter(a => fits(a, a.name)).sort((x, y) => x.name.localeCompare(y.name)).map(a => ({ a, title: a.name }))
    rows = q ? [...all, ...open] : [...open, ...all]
    at = Math.max(0, Math.min(at, rows.length - 1))
    const part = (name, list) => list.length ? `<li class="head">${name}</li>` + list.map(r => {
      const i = rows.indexOf(r)
      return `<li class="${i === at ? 'on' : ''}"><button type="button" data-i="${i}">${icon(r.a)}${r.title}<small>${on ? '' : r.a.on}</small></button></li>`
    }).join('') : ''
    const parts = [part('Apps', all), part('Open Windows', open)]
    $('rows').innerHTML = rows.length ? (q ? parts : parts.reverse()).join('') : '<li class="empty">Nothing by that name</li>'
  }
  function show(r) {
    if (!r) return
    $('opened-name').textContent = r.title
    $('opened-on').textContent = r.a.on
    $('opened-body').innerHTML = looks[r.a.kind]
    $('launcher').hidden = true
    $('opened').hidden = $('again').hidden = false
    $('say').textContent = `${r.title} from ${r.a.on} opened in a window`
    $('again').focus({ preventScroll: true })
  }
  function launcher() {
    $('opened').hidden = $('again').hidden = true
    $('launcher').hidden = false
    $('q').value = ''; at = 0
    draw()
    $('q').focus({ preventScroll: true })
  }
  $('q').addEventListener('input', () => { at = 0; draw() })
  $('q').addEventListener('keydown', e => {
    if (e.isComposing) return
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
      e.preventDefault()
      if (rows.length) at = (at + (e.key === 'ArrowDown' ? 1 : -1) + rows.length) % rows.length
      draw()
      // Scrolls the list only, never the page.
      const li = document.querySelector('#rows .on'), box = $('rows')
      if (li) box.scrollTop = Math.max(Math.min(box.scrollTop, li.offsetTop - box.offsetTop - 30), li.offsetTop - box.offsetTop + li.offsetHeight + 8 - box.clientHeight)
    } else if (e.key === 'Enter') { e.preventDefault(); show(rows[at]) }      // or it would press the button that gets the focus
  })
  $('rows').addEventListener('click', e => { const b = e.target.closest('button'); if (b) show(rows[b.dataset.i]) })
  document.querySelector('.chips').addEventListener('click', e => {
    const b = e.target.closest('button')
    if (!b) return
    on = b.dataset.on; at = 0
    document.querySelectorAll('.chips button').forEach(x => x.setAttribute('aria-pressed', x === b))
    draw()
  })
  $('again').addEventListener('click', launcher)
  $('close').addEventListener('click', launcher)
  $('phone-grid').innerHTML = apps.map(a => `<span>${icon(a)}${a.name}</span>`).join('')
  draw()
})()

document.getElementById('copy').addEventListener('click', async e => {
  const code = document.getElementById('install'), b = e.currentTarget;
  try { await navigator.clipboard.writeText(code.textContent); b.textContent = 'Copied'; }
  catch { getSelection().selectAllChildren(code); b.textContent = 'Selected'; }        // not allowed here: ready to be copied by hand
  setTimeout(() => { b.textContent = 'Copy'; }, 1800);
});

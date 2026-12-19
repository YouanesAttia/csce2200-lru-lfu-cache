import { h, svg, clear, S, until, fmtUntil, nowEst } from './lib.js';

export function mount(root) {
  const lruBox = h('div', null), heapBox = h('div', null), expBox = h('div', null);
  root.append(
    h('div', { class: 'pagehead' }, h('h1', null, 'Data structures'), h('div', { class: 'chips', id: 'st-chips' })),
    h('p', { class: 'lede' }, 'Each diagram is drawn from the engine’s live internal state: the actual LRU linked list, LFU frequency buckets, and expiration heap. The highlighted entry is the key your last command touched.'),
    h('section', null, h('h2', null, 'Replacement-policy structure'), lruBox),
    h('section', null, h('h2', null, 'Indexed min-heap of expirations'), heapBox),
    h('section', null, h('h2', null, 'Expiration order'), expBox));

  return function update() {
    const s = S.state, last = S.lastEvent && S.lastEvent.key;
    const chips = root.querySelector('#st-chips'); clear(chips).append(
      h('span', { class: 'chip' }, 'policy ', h('b', null, s.policy.toUpperCase())),
      h('span', { class: 'chip' }, s.policy === 'lru' ? 'list ' : 'LFU ', h('b', { class: s.lru && !s.lru.valid || s.lfu && !s.lfu.valid ? 'valid bad' : '' }, (s.lru || s.lfu).valid ? 'consistent' : 'INCONSISTENT')),
      h('span', { class: 'chip' }, 'heap ', h('b', null, s.heap.valid ? 'valid' : 'INVALID')));

    
  // ---- LRU list / LFU frequency buckets ----
  clear(lruBox);

  if (s.policy === 'lfu') {
    const buckets = s.lfu ? s.lfu.buckets : [];
    const minFrequency = s.lfu ? s.lfu.minFrequency : 0;

    // The first bucket at the minimum frequency contains
    // the next eviction candidate at its LRU (tail) position.
    const minBucket = buckets.find(
      (bucket) => bucket.frequency === minFrequency
    );

    const evictionCandidate =
      minBucket && minBucket.keys.length
        ? minBucket.keys[minBucket.keys.length - 1]
        : null;

    if (!buckets.length) {
      lruBox.append(
        h('div', { class: 'empty' }, 'The LFU cache is empty.')
      );
    } else {
      const bucketElements = buckets.map((bucket) => {
        const keys = bucket.keys;

        const keyElements = keys.map((key, index) => {
          const isMRU = index === 0;
          const isLRU = index === keys.length - 1;
          const isVictim = key === evictionCandidate;

          let role = '';

          if (isMRU && isLRU) {
            role = 'MRU · LRU';
          } else if (isMRU) {
            role = 'MRU';
          } else if (isLRU) {
            role = 'LRU';
          }

          return h(
            'div',
            {
              class:
                'lfu-key' +
                (isMRU ? ' mru' : '') +
                (isLRU ? ' lru' : '') +
                (isVictim ? ' evict' : '') +
                (key === last ? ' touched' : ''),
              title: key
            },
            h('span', { class: 'lfu-key-name' }, key),
            role
              ? h('span', { class: 'lfu-key-role' }, role)
              : null,
            isVictim
              ? h('span', { class: 'lfu-evict-tag' }, 'NEXT EVICTION')
              : null
          );
        });

        return h(
          'div',
          { class: 'lfu-bucket' },
          h(
            'div',
            { class: 'lfu-bucket-heading' },
            h(
              'strong',
              null,
              'Frequency ' + bucket.frequency
            ),
            bucket.frequency === minFrequency
              ? h('span', { class: 'lfu-min-tag' }, 'MIN FREQUENCY')
              : null
          ),
          h(
            'div',
            { class: 'lfu-bucket-keys' },
            keyElements
          )
        );
      });

      lruBox.append(
        h('div', { class: 'lfu-buckets' }, bucketElements),
        h(
          'div',
          { class: 'legend' },
          'Buckets are displayed in the exact order supplied by ' +
            'LFUCache::inspectBuckets(). Keys are displayed from MRU ' +
            'to LRU within each bucket.'
        ),
        h(
          'div',
          { class: 'lfu-summary' },
          h(
            'span',
            null,
            'Minimum frequency: ',
            h('b', null, String(minFrequency))
          ),
          h(
            'span',
            null,
            'Next eviction candidate: ',
            h(
              'b',
              { class: 'mono' },
              evictionCandidate === null
                ? 'None'
                : evictionCandidate
            )
          )
        )
      );
    }
  } else if (!s.entries.length) {
    lruBox.append(
      h('div', { class: 'empty' },
        'The list is empty (head = tail = null).'
      )
    );
  } else {
    const n = s.entries.length;
    const kids = [];

    s.entries.forEach((e, i) => {
      if (i) {
        kids.push(
          h('div', {
            class: 'link',
            'aria-hidden': 'true'
          }, '⇄')
        );
      }

      kids.push(
        h(
          'div',
          {
            class:
              'node' +
              (i === 0 ? ' mru' : '') +
              (i === n - 1 ? ' lru' : '') +
              (e.key === last ? ' touched' : '')
          },
          (i === 0 || i === n - 1)
            ? h(
                'span',
                { class: 'flag' },
                i === 0 && n === 1
                  ? 'head · tail'
                  : i === 0
                    ? 'head · MRU'
                    : 'tail · LRU'
              )
            : null,
          h('div', { class: 'k', title: e.key }, e.key),
          h('div', { class: 'v', title: e.value }, e.value)
        )
      );
    });

    lruBox.append(
      h('div', { class: 'chain' }, kids),
      h(
        'div',
        { class: 'legend' },
        'GET and SET move a key to the head. When the cache is full, ' +
          'the tail is evicted — next victim: ',
        h('b', { class: 'mono' }, s.entries[n - 1].key),
        '.'
      )
    );
  }


    // ---- heap ----
    clear(heapBox);
    const nodes = s.heap.nodes;
    if (!nodes.length) heapBox.append(h('div', { class: 'empty' }, 'The heap is empty — no cached entry has a TTL. SET a key with a TTL to see it appear.'));
    else {
      heapBox.append(heapSvg(nodes, last));
      heapBox.append(h('div', { class: 'cells', 'aria-label': 'Heap array' }, nodes.map((nd) => cell(nd, last))));
      heapBox.append(h('div', { class: 'legend' }, 'Array view: parent of slot i is ⌊(i−1)/2⌋. The index map (key → slot) is what lets the engine cancel or retime any key in O(log n); the engine’s validate() checks it agrees with this array: ',
        h('span', { class: 'valid ' + (s.heap.valid ? 'ok' : 'bad') }, s.heap.valid ? 'agrees' : 'DOES NOT AGREE'), '.'));
      heapBox.append(h('table', { style: 'margin-top:14px;max-width:420px' }, h('thead', null, h('tr', null, h('th', null, 'Key'), h('th', { class: 'num' }, 'Maps to slot'))),
        h('tbody', null, [...nodes].sort((a, b) => a.key.localeCompare(b.key)).map((nd) => h('tr', { 'data-key': nd.key }, h('td', { class: 'mono' }, nd.key), h('td', { class: 'num' }, nd.index))))));
    }

    // ---- expiry order ----
    clear(expBox);
    const timed = s.entries.filter((e) => e.expiry != null);
    const sorted = [...nodes].sort((a, b) => a.expiry - b.expiry);
    if (!sorted.length) expBox.append(h('div', { class: 'empty' }, 'No TTLs scheduled.'));
    else expBox.append(h('table', null,
      h('thead', null, h('tr', null, ['#', 'Key', 'Deadline (engine time)', 'In'].map((x, i) => h('th', { class: i === 0 || i === 2 ? 'num' : '' }, x)))),
      h('tbody', null, sorted.map((nd, i) => h('tr', { class: nd.key === last ? 'touched' : '' }, h('td', { class: 'num muted' }, i + 1), h('td', { class: 'mono' }, nd.key), h('td', { class: 'num' }, nd.expiry), h('td', { class: 'mono' }, fmtUntil(nd.expiry)))))),
      h('div', { class: 'legend' }, 'Engine time now: ' + nowEst() + (s.clock.mode === 'fake' ? ' (manual clock)' : ' (system clock, seconds since epoch)') + ' · expired entries are removed on GET or SWEEP once their deadline ≤ now. Cache eviction does not remove an entry from this heap: its scheduled expiration remains active and SWEEP can remove its persistent record even when it is no longer cached.'));
  };
}

function cell(nd, last) {
  const c = h('div', { class: 'cell' + (nd.key === last ? ' hl' : ''), 'data-idx': nd.index }, h('i', null, nd.index), h('span', { title: nd.key }, nd.key.length > 9 ? nd.key.slice(0, 8) + '…' : nd.key), h('i', null, fmtUntil(nd.expiry)));
  return c;
}

function heapSvg(nodes, last) {
  const n = nodes.length, levels = Math.floor(Math.log2(n)) + 1, R = 24, GX = 66, GY = 78;
  const leaves = Math.pow(2, levels - 1), W = Math.max(520, leaves * GX + 40), H = levels * GY + 14;
  const pos = (i) => { const lv = Math.floor(Math.log2(i + 1)), idx = i + 1 - Math.pow(2, lv), slots = Math.pow(2, lv); return { x: (idx + 0.5) * (W / slots), y: 34 + lv * GY }; };
  const g = [];
  nodes.forEach((nd, i) => { if (i === 0) return; const a = pos((i - 1) >> 1), b = pos(i); g.push(svg('line', { x1: a.x, y1: a.y, x2: b.x, y2: b.y, stroke: 'var(--line-2)', 'stroke-width': 1.2 })); });
  nodes.forEach((nd, i) => {
    const p = pos(i), root = i === 0, hot = nd.key === last;
    const grp = svg('g', { 'data-idx': i });
    grp.append(svg('circle', { cx: p.x, cy: p.y, r: R, fill: hot ? 'rgba(155,185,154,.18)' : 'var(--bg)', stroke: root ? 'var(--sand)' : hot ? 'var(--sage)' : 'var(--line-2)', 'stroke-width': root || hot ? 2 : 1.2 }),
      svg('text', { x: p.x, y: p.y - 2, 'text-anchor': 'middle', 'font-size': 11, fill: 'var(--ink)' }, nd.key.length > 6 ? nd.key.slice(0, 5) + '…' : nd.key),
      svg('text', { x: p.x, y: p.y + 11, 'text-anchor': 'middle', 'font-size': 10, fill: 'var(--sand)' }, fmtUntil(nd.expiry)),
      svg('text', { x: p.x + R - 2, y: p.y - R + 6, 'font-size': 10, fill: 'var(--ink-3)' }, '[' + i + ']'),
      svg('title', null, nd.key + ' · slot ' + i + ' · deadline ' + nd.expiry));
    g.push(grp);
  });
  const el = svg('svg', { viewBox: '0 0 ' + W + ' ' + H, width: W, height: H, role: 'img', 'aria-label': 'Min-heap of ' + n + ' expiry entries; root is the earliest deadline' }, g);
  const wrap = h('div', { class: 'heapwrap' }, el);
  // hover links a tree node to its array cell
  wrap.addEventListener('mouseover', (e) => { const g2 = e.target.closest('g[data-idx]'); document.querySelectorAll('.cell.hl-h').forEach((c) => c.classList.remove('hl-h', 'hl')); if (g2) { const c = document.querySelector('.cell[data-idx="' + g2.dataset.idx + '"]'); if (c) c.classList.add('hl-h', 'hl'); } });
  return wrap;
}

(() => {
  const editor = document.querySelector('[data-glyph]');
  if (!editor) return;

  const zh = document.documentElement.lang.startsWith('zh');
  const rows = editor.querySelector('.glyph-rows');
  const value = editor.querySelector('#os-bitmap');
  const initial = [17, 17, 17, 31, 17, 17, 17];
  const bytes = initial.slice();
  const hex = n => n.toString(16).padStart(2, '0');

  function draw() {
    for (const [y, row] of Array.from(rows.children).entries()) {
      for (const [x, pixel] of Array.from(row.querySelectorAll('button')).entries()) {
        pixel.setAttribute('aria-pressed', String(Boolean(bytes[y] & (16 >> x))));
      }
      row.querySelector('code').textContent = '0x' + hex(bytes[y]);
    }
    value.textContent = '0x' + bytes.map(hex).join('');
  }

  for (let y = 0; y < bytes.length; y++) {
    const row = document.createElement('div');
    for (let x = 0; x < 5; x++) {
      const pixel = document.createElement('button');
      pixel.type = 'button';
      pixel.setAttribute('aria-label', zh ? `第${y + 1}行第${x + 1}列` : `Row ${y + 1}, column ${x + 1}`);
      pixel.addEventListener('click', () => {
        bytes[y] ^= 16 >> x;
        draw();
      });
      row.append(pixel);
    }
    row.append(document.createElement('code'));
    rows.append(row);
  }

  editor.querySelector('[data-reset]').addEventListener('click', () => {
    bytes.splice(0, bytes.length, ...initial);
    draw();
  });
  draw();
  editor.hidden = false;
})();

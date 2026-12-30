/* Astrala chat widget for a published agent.
 *
 *   <script src="https://YOUR-SERVER/static/widget.js" data-agent="SLUG" data-key="WIDGET_KEY_ID" async></script>
 *
 * Optional: data-label="Chat with us", data-color="#2f6fd6", data-position="left", data-open="true".
 * Adds a launcher button and, when opened, an iframe with /embed/<slug>?key=<id> from the same server.
 * The frame only loads on sites listed in the widget key's allowed origins (frame-ancestors).
 * Nothing secret is in this tag: the key id is public; the conversation runs inside the frame.
 * Styles are set through the DOM (no <style> element), so a strict page CSP does not block them. */
(function () {
  'use strict';
  var me = document.currentScript;
  if (!me || !me.src) return;
  var slug = me.getAttribute('data-agent') || '';
  var key = me.getAttribute('data-key') || '';
  if (!/^[a-z0-9-]{3,48}$/.test(slug) || !/^[a-f0-9]{12}$/.test(key)) {
    console.warn('Astrala widget: data-agent (the agent address) and data-key (a widget key id) are required.');
    return;
  }
  var base = new URL(me.src).origin;
  var label = (me.getAttribute('data-label') || 'Chat').slice(0, 40);
  var color = /^#[0-9a-fA-F]{6}$/.test(me.getAttribute('data-color') || '') ? me.getAttribute('data-color') : '#5847c8';
  var left = me.getAttribute('data-position') === 'left';
  var id = 'astrala-widget-' + key;
  if (document.getElementById(id)) return;

  function css(node, props) { for (var k in props) node.style.setProperty(k, props[k]); return node; }
  function onAccent(hex) {
    var c = [1, 3, 5].map(function (i) { var v = parseInt(hex.slice(i, i + 2), 16) / 255; return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4); });
    return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2] > 0.4 ? '#000000' : '#ffffff';
  }

  var root = css(document.createElement('div'), { position: 'fixed', bottom: '20px', 'z-index': '2147483000', 'font-family': 'system-ui, sans-serif' });
  root.id = id;
  root.style.setProperty(left ? 'left' : 'right', '20px');

  var button = css(document.createElement('button'), {
    display: 'flex', 'align-items': 'center', gap: '8px', height: '56px', padding: '0 20px', border: '0', 'border-radius': '28px',
    background: color, color: onAccent(color), font: '600 15px system-ui, sans-serif', cursor: 'pointer', 'max-width': 'calc(100vw - 40px)',
    'box-shadow': '0 4px 16px rgba(0,0,0,.25)',
  });
  button.type = 'button';
  button.setAttribute('aria-expanded', 'false');
  button.setAttribute('aria-controls', id + '-frame');
  button.className = 'astrala-launcher';
  var dot = css(document.createElement('span'), { width: '10px', height: '10px', 'border-radius': '50%', background: 'currentColor', opacity: '.8' });
  dot.setAttribute('aria-hidden', 'true');
  var text = document.createElement('span');
  text.textContent = label;
  css(text, { overflow: 'hidden', 'text-overflow': 'ellipsis', 'white-space': 'nowrap' });
  button.appendChild(dot);
  button.appendChild(text);

  var frame = null;
  var open = false;

  function layout() {
    if (!frame) return;
    var small = window.innerWidth <= 480;
    css(frame, small
      ? { position: 'fixed', top: '0', left: '0', right: '0', bottom: '0', width: '100vw', height: '100%', 'border-radius': '0' }
      : { position: 'fixed', top: 'auto', bottom: '88px', width: '380px', height: 'min(620px, calc(100vh - 120px))', 'border-radius': '16px' });
    if (!small) { frame.style.setProperty(left ? 'left' : 'right', '20px'); frame.style.removeProperty(left ? 'right' : 'left'); }
  }

  /* `focus` is false when the person did not ask for the change (data-open, a window resize), so the page keeps it. */
  function show(value, focus) {
    open = value;
    if (open && !frame) {
      frame = css(document.createElement('iframe'), { border: '0', background: '#fff', 'box-shadow': '0 8px 32px rgba(0,0,0,.3)', 'color-scheme': 'normal' });
      frame.id = id + '-frame';
      frame.className = 'astrala-frame';
      frame.title = label;
      frame.src = base + '/embed/' + encodeURIComponent(slug) + '?key=' + encodeURIComponent(key);
      frame.setAttribute('allow', 'clipboard-write');
      frame.setAttribute('referrerpolicy', 'no-referrer');
      root.appendChild(frame);
      layout();
    }
    if (frame) frame.style.display = open ? 'block' : 'none';
    button.setAttribute('aria-expanded', String(open));
    button.style.display = open && window.innerWidth <= 480 ? 'none' : 'flex';
    if (!focus) return;
    if (open) frame.focus(); else button.focus();
  }

  button.addEventListener('click', function () { show(!open, true); });
  button.addEventListener('keydown', function (e) { if (e.key === 'Escape' && open) show(false, true); });
  window.addEventListener('resize', function () { layout(); if (open) show(true, false); });
  window.addEventListener('message', function (e) {
    // Only the frame we created, from our own server, may close the panel.
    if (!frame || e.source !== frame.contentWindow || e.origin !== base) return;
    if (e.data && e.data.type === 'astrala:close') show(false, true);
  });

  root.appendChild(button);
  function mount() {
    document.body.appendChild(root);
    if (me.getAttribute('data-open') === 'true') show(true, false);
  }
  if (document.body) mount(); else document.addEventListener('DOMContentLoaded', mount);
})();

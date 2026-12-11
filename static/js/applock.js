// The lock screen (/lock, local mode). The lock is enforced by the server (astrala/features/appx.py):
// while locked every API call answers 423, so this page only sends the passphrase and goes back to the app.
(function () {
  var form = document.getElementById('lock-form');
  var input = document.getElementById('lock-pass');
  var msg = document.getElementById('lock-msg');
  form.addEventListener('submit', function (e) {
    e.preventDefault();
    msg.textContent = '';
    fetch('/api/appx/lock/unlock', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ passphrase: input.value }) })
      .then(function (r) {
        if (r.ok) { location.replace('/'); return; }
        return r.json().then(function (j) {
          msg.textContent = r.status === 429 ? 'Too many attempts. Try again in ' + Math.ceil(j.retry_after || 1) + ' s.' : (j.error || 'Wrong passphrase.');
          input.select();
        });
      })
      .catch(function () { msg.textContent = 'The local server is not reachable.'; });
  });
})();

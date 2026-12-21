// Switches page script: switch states and remaining auto-off seconds arrive
// via /sensorstatusevents (switchN, timerN); a toggle posts to /switchGpio
// with the auto-off seconds from its row.
static const char sensorstatussse[] PROGMEM = R"====(<script>
(function () {
  function fmt(t) { var m = Math.floor(t / 60), s = t % 60; return m + ':' + (s < 10 ? '0' : '') + s; }
  function apply(d) {
    for (var i = 0; d['switch' + i] !== undefined; i++) {
      var on = d['switch' + i] > 0, t = d['timer' + i] || 0, c = document.getElementById('s' + i), e = document.getElementById('st' + i);
      if (c && !c.getAttribute('data-busy')) c.checked = on;
      if (e) e.textContent = on ? (t > 0 ? 'On, off in ' + fmt(t) : 'On') : 'Off';
    }
  }
  var all = document.querySelectorAll('.toggle[data-ch]');
  for (var k = 0; k < all.length; k++) (function (c) {
    c.addEventListener('change', function () {
      var i = c.getAttribute('data-ch'), t = parseInt(document.getElementById('t' + i).value, 10) || 0;
      c.setAttribute('data-busy', '1');
      fetch('/switchGpio', { method: 'POST', headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
                             body: 'channel=' + i + '&val=' + (c.checked ? 1 : 0) + '&timer=' + t })
        .then(function (r) { return r.json(); }).then(apply).catch(function () {})
        .then(function () { c.removeAttribute('data-busy'); });
    });
  })(all[k]);
  if (window.EventSource) new EventSource('/sensorstatusevents').onmessage = function (e) { apply(JSON.parse(e.data)); };
})();
</script>)====";

#pragma once

// Single-page UI: live camera stream, a "Read die" button (reuses the same
// detection pipeline the serial commands use), and a Setup button that
// opens the WiFi scan/connect panel - same modal pattern as smart-catanv2.
const char INDEX_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Catan Dice Eye</title>
<style>
  body { font-family: -apple-system, Arial, sans-serif; text-align: center; background: #f5f5f5; margin: 0; padding: 20px; }
  h1 { font-size: 22px; }
  #stream { max-width: 100%; width: 320px; border: 2px solid #333; border-radius: 8px; background: #000; }
  .row { margin: 14px 0; }
  button { font-size: 16px; padding: 10px 18px; border-radius: 6px; border: none; background: #3a6ea5; color: white; cursor: pointer; margin: 4px; }
  button:disabled { opacity: 0.5; }
  #readResult { font-size: 28px; font-weight: bold; margin-top: 8px; min-height: 36px; }
  .gear-button { background: #a53a3a; }
  .modal { display: none; position: fixed; inset: 0; background: rgba(0,0,0,0.5); }
  .modal-content { background: white; max-width: 380px; margin: 40px auto; padding: 20px; border-radius: 10px; text-align: left; }
  .wifi-networks-list { list-style: none; margin: 10px 0; padding: 0; max-height: 180px; overflow-y: auto; }
  .wifi-networks-list li { display: flex; justify-content: space-between; padding: 8px 6px; border-bottom: 1px solid #eee; cursor: pointer; }
  .wifi-networks-list li:hover { background: #f0f0f0; }
  .settings-input { width: 100%; padding: 8px; box-sizing: border-box; margin-top: 4px; }
  .status-box { background: #f5f5f5; border-radius: 6px; padding: 8px 10px; margin: 8px 0; font-size: 13px; line-height: 1.6; }
</style>
</head>
<body>
  <h1>Catan Dice Eye</h1>
  <img id="stream" src="" style="display:none">
  <div id="streamPlaceholder" style="width:320px;max-width:100%;height:180px;margin:0 auto;background:#000;border:2px solid #333;border-radius:8px;color:#888;display:flex;align-items:center;justify-content:center;">No roll yet</div>
  <div class="row">
    <button id="streamToggleBtn">Show live camera</button>
  </div>
  <div class="row">
    <label for="samplesInput">Samples: </label>
    <input type="number" id="samplesInput" value="5" min="1" max="15" style="width:50px">
  </div>
  <div class="row">
    <button id="readBtn">Read dice</button>
    <button class="gear-button" id="setupBtn">Setup</button>
    <button class="gear-button" id="tuningBtn">Tuning</button>
  </div>
  <div class="row">
    <label><input type="checkbox" id="autoToggle" checked> Auto-detect rolls</label>
  </div>
  <div class="row">
    <label><input type="checkbox" id="batteryToggle"> Battery mode (sleep between rolls, wake on touch button)</label>
    <span id="batteryStatus" style="font-size:12px;color:#a53a3a;"></span>
  </div>
  <div id="readResult"></div>

  <div id="setupModal" class="modal">
    <div class="modal-content">
      <h2>Setup</h2>
      <h3>Board</h3>
      <label>API endpoint (every valid roll is sent here)</label>
      <input type="text" id="apiEndpointInput" class="settings-input" placeholder="http://smartcatan.local/setDice?dice1=6&amp;dice2=2">
      <label>Auto-detect check interval, ms (1000 = 1 fps; lower = faster but more camera load)</label>
      <input type="number" id="watchIntervalInput" class="settings-input" min="100" max="10000">
      <label>LED brightness (0-255)</label>
      <input type="number" id="ledInput" class="settings-input" min="0" max="255">
      <br><br>
      <button id="saveSetupBtn">Save</button>
      <span id="setupStatus"></span>
      <h3>WiFi</h3>
      <div id="wifiCurrentStatus" class="status-box">Loading...</div>
      <p>Pick the network this board should connect to.</p>
      <button id="scanBtn">Scan Networks</button>
      <ul id="networksList" class="wifi-networks-list"></ul>
      <label>Network Name (SSID)</label>
      <input type="text" id="ssidInput" class="settings-input">
      <label>Password</label>
      <input type="password" id="passInput" class="settings-input">
      <br><br>
      <button id="connectBtn">Connect</button>
      <span id="connectStatus"></span>
      <br><br>
      <button id="closeSetupBtn" style="background:#888">Close</button>
    </div>
  </div>

  <div id="tuningModal" class="modal">
    <div class="modal-content">
      <h2>Detection Tuning</h2>
      <p>Normally no need to change these. If the camera height changes, adjust the die size and pip areas; if the lighting changes, the exposure and offset.</p>
      <label>Adaptive offset (contrast needed to count as a pip, 0-255)</label>
      <input type="number" id="offsetInput" class="settings-input" min="0" max="255">
      <label>Adaptive radius (must stay smaller than a single die face, px)</label>
      <input type="number" id="radiusInput" class="settings-input" min="1" max="255">
      <label>Min pip area (px&sup2; - a candidate pip smaller than this is rejected as noise)</label>
      <input type="number" id="minAreaInput" class="settings-input" min="1" max="10000">
      <label>Max pip area (px&sup2; - a candidate pip larger than this is rejected)</label>
      <input type="number" id="maxAreaInput" class="settings-input" min="1" max="10000">
      <label>Die size (width of one die in the camera image, px)</label>
      <input type="number" id="dieSizeInput" class="settings-input" min="10" max="200">
      <label>Exposure (0-1200)</label>
      <input type="number" id="exposureInput" class="settings-input" min="0" max="1200">
      <br><br>
      <button id="applyTuningBtn">Apply</button>
      <button id="resetTuningBtn" style="background:#a53a3a">Reset to defaults</button>
      <span id="tuningStatus"></span>
      <br><br>
      <button id="closeTuningBtn" style="background:#888">Close</button>
    </div>
  </div>

<script>
// The MJPEG stream lives on its own server (port 81) - see web_server.cpp.
// Pulling frames continuously stresses the camera and WiFi radio (they share
// the same chip), so the stream is opt-in and stops when you hide it.
const streamImg = document.getElementById('stream');
const streamPlaceholder = document.getElementById('streamPlaceholder');
const streamToggleBtn = document.getElementById('streamToggleBtn');
const streamUrl = 'http://' + location.hostname + ':81/stream';
let streamOn = false;
let photoSeq = 0; // reading whose photo to show while the live view is off; 0 = none yet

function updateView() {
  const src = streamOn ? streamUrl : (photoSeq > 0 ? '/photo?seq=' + photoSeq : '');
  streamImg.src = src;
  streamImg.style.display = src ? '' : 'none';
  streamPlaceholder.style.display = src ? 'none' : 'flex';
  streamToggleBtn.textContent = streamOn ? 'Hide live camera' : 'Show live camera';
}
streamToggleBtn.addEventListener('click', () => { streamOn = !streamOn; updateView(); });

const readBtn = document.getElementById('readBtn');
const readResult = document.getElementById('readResult');
const samplesInput = document.getElementById('samplesInput');
const autoToggle = document.getElementById('autoToggle');
const batteryToggle = document.getElementById('batteryToggle');

function applyReading(data) {
  if (data.valid) {
    readResult.textContent = data.die1PipCount + ' + ' + data.die2PipCount + ' = ' + data.total +
      ' (' + data.agreeingSamples + '/' + data.samples + ' agreed)';
  } else if (data.die1Valid && data.die2Valid) {
    readResult.textContent = 'Not sure: ' + data.die1PipCount + ' + ' + data.die2PipCount +
      ' (only ' + data.agreeingSamples + '/' + data.samples + ' agreed, not sent)';
  } else {
    const d1 = data.die1Valid ? data.die1PipCount : '?';
    const d2 = data.die2Valid ? data.die2PipCount : '?';
    readResult.textContent = 'No clear reading (die1: ' + d1 + ', die2: ' + d2 + ', ' + data.blobsFound + ' blobs)';
  }
}

readBtn.addEventListener('click', () => {
  readBtn.disabled = true;
  readResult.textContent = 'Reading...';
  const samples = samplesInput.value || 5;
  fetch('/read?samples=' + samples).then(r => r.json()).then(applyReading)
    .catch(() => { readResult.textContent = 'Error reading die'; })
    .finally(() => { readBtn.disabled = false; });
});

// Samples and Battery mode are persisted board settings (also used by
// automatic roll detection, not just this page) - load them on page open,
// and save immediately when changed rather than only on the next "Read
// dice" press.
fetch('/tuning').then(r => r.json()).then(data => {
  samplesInput.value = data.samples;
  batteryToggle.checked = data.batteryMode;
}).catch(() => {});
samplesInput.addEventListener('change', () => {
  fetch('/tuning?samples=' + samplesInput.value).catch(() => {});
});

autoToggle.addEventListener('change', () => {
  fetch('/autodetect?enabled=' + (autoToggle.checked ? 1 : 0)).catch(() => {});
});

const batteryStatus = document.getElementById('batteryStatus');
batteryToggle.addEventListener('change', () => {
  // The board can be asleep (or about to fall asleep) right when this
  // fires, so the request can silently fail to reach it - verify the
  // response actually confirms the requested state rather than assuming
  // it worked just because the checkbox was clicked.
  const requested = batteryToggle.checked;
  batteryStatus.textContent = 'Saving...';
  fetch('/tuning?batteryMode=' + (requested ? 1 : 0)).then(r => r.json()).then(data => {
    if (data.batteryMode !== requested) {
      batteryToggle.checked = data.batteryMode;
      batteryStatus.textContent = "Didn't take effect - try again";
      return;
    }
    // Turning battery mode on also turns auto-detect on server-side (it's
    // what battery mode relies on to catch a roll during its brief awake
    // window) - reflect that in the UI too. Turning battery mode off
    // doesn't touch auto-detect at all, on either side.
    if (requested) autoToggle.checked = true;
    batteryStatus.textContent = '';
  }).catch(() => {
    batteryToggle.checked = !requested;
    batteryStatus.textContent = "Board unreachable (asleep?) - press the touch button and try again";
  });
});

// Picks up results from automatic roll detection (the board watches for a
// throw + the dice going still on its own) without needing a button press -
// also reflects the most recent manual read, since both go through the
// same server-side "latest" state.
let lastSeq = -1;
function pollLatest() {
  fetch('/latest').then(r => r.json()).then(data => {
    if (data.seq !== lastSeq) {
      lastSeq = data.seq;
      if (data.seq > 0) applyReading(data);
      photoSeq = data.seq;
      if (!streamOn) updateView();
    }
  }).catch(() => {});
}
pollLatest();
setInterval(pollLatest, 1500);

const setupModal = document.getElementById('setupModal');
const networksList = document.getElementById('networksList');
const ssidInput = document.getElementById('ssidInput');
const passInput = document.getElementById('passInput');
const connectStatus = document.getElementById('connectStatus');
const wifiCurrentStatus = document.getElementById('wifiCurrentStatus');

function loadWifiStatus() {
  wifiCurrentStatus.textContent = 'Loading current status...';
  fetch('/wifi/status').then(r => r.json()).then(data => {
    let lines = [];
    if (data.connected) {
      lines.push('Connected to: ' + data.ssid);
      lines.push('IP address: ' + data.ip);
    } else if (data.apActive) {
      lines.push("Not connected - setup AP 'catan-dice-eye' is active");
    } else {
      lines.push('Not connected');
    }
    lines.push('MAC address: ' + data.mac);
    wifiCurrentStatus.innerHTML = lines.join('<br>');
  }).catch(() => { wifiCurrentStatus.textContent = 'Error loading status.'; });
}

const apiEndpointInput = document.getElementById('apiEndpointInput');
const watchIntervalInput = document.getElementById('watchIntervalInput');
const ledInput = document.getElementById('ledInput');
const setupStatus = document.getElementById('setupStatus');

function applyBoardSettings(data) {
  apiEndpointInput.value = data.apiEndpoint;
  watchIntervalInput.value = data.watchIntervalMs;
  ledInput.value = data.ledBrightness;
}
function loadBoardSettings() {
  setupStatus.textContent = '';
  fetch('/tuning').then(r => r.json()).then(applyBoardSettings)
    .catch(() => { setupStatus.textContent = 'Error loading current values.'; });
}
document.getElementById('saveSetupBtn').addEventListener('click', () => {
  const params = new URLSearchParams({
    apiEndpoint: apiEndpointInput.value.trim(),
    watchIntervalMs: watchIntervalInput.value,
    ledBrightness: ledInput.value
  });
  setupStatus.textContent = 'Saving...';
  fetch('/tuning?' + params.toString()).then(r => r.json()).then(data => {
    applyBoardSettings(data);
    setupStatus.textContent = 'Saved.';
  }).catch(() => { setupStatus.textContent = 'Error saving.'; });
});

function scanNetworks() {
  networksList.innerHTML = '<li>Scanning...</li>';
  fetch('/wifi/scan').then(r => r.json()).then(networks => {
    networksList.innerHTML = '';
    if (networks.length === 0) { networksList.innerHTML = '<li>No networks found.</li>'; return; }
    networks.sort((a, b) => b.rssi - a.rssi);
    networks.forEach(net => {
      const li = document.createElement('li');
      li.innerHTML = '<span>' + (net.secure ? '🔒 ' : '') + net.ssid + '</span><span>' + net.rssi + ' dBm</span>';
      li.addEventListener('click', () => { ssidInput.value = net.ssid; passInput.focus(); });
      networksList.appendChild(li);
    });
  }).catch(() => { networksList.innerHTML = '<li>Error scanning.</li>'; });
}

document.getElementById('setupBtn').addEventListener('click', () => {
  setupModal.style.display = 'block';
  loadBoardSettings();
  loadWifiStatus();
  scanNetworks();
});
document.getElementById('closeSetupBtn').addEventListener('click', () => { setupModal.style.display = 'none'; });
document.getElementById('scanBtn').addEventListener('click', scanNetworks);
document.getElementById('connectBtn').addEventListener('click', () => {
  const ssid = ssidInput.value.trim();
  if (!ssid) { connectStatus.textContent = 'Enter a network name first'; return; }
  const params = new URLSearchParams({ ssid, password: passInput.value });
  connectStatus.textContent = 'Connecting... (up to 20s)';
  fetch('/wifi/connect?' + params.toString()).then(r => r.json()).then(data => {
    if (data.connected) {
      connectStatus.textContent = 'Connected! IP: ' + data.ip;
      loadWifiStatus();
    } else if (data.revertedToPrevious) {
      connectStatus.textContent = "Couldn't connect - reverted to the previous network.";
    } else {
      connectStatus.textContent = "Couldn't connect - check the password.";
    }
  }).catch(() => { connectStatus.textContent = 'Error - board may be switching networks.'; });
});
window.addEventListener('click', (e) => { if (e.target == setupModal) setupModal.style.display = 'none'; });

const tuningModal = document.getElementById('tuningModal');
const offsetInput = document.getElementById('offsetInput');
const radiusInput = document.getElementById('radiusInput');
const minAreaInput = document.getElementById('minAreaInput');
const maxAreaInput = document.getElementById('maxAreaInput');
const dieSizeInput = document.getElementById('dieSizeInput');
const exposureInput = document.getElementById('exposureInput');
const tuningStatus = document.getElementById('tuningStatus');

function applyTuningValues(data) {
  offsetInput.value = data.adaptiveOffset;
  radiusInput.value = data.adaptiveRadius;
  minAreaInput.value = data.minBlobArea;
  maxAreaInput.value = data.maxBlobArea;
  dieSizeInput.value = data.dieSize;
  exposureInput.value = data.exposure;
}

function loadTuning() {
  fetch('/tuning').then(r => r.json()).then(applyTuningValues)
    .catch(() => { tuningStatus.textContent = 'Error loading current values.'; });
}

document.getElementById('tuningBtn').addEventListener('click', () => {
  tuningModal.style.display = 'block';
  tuningStatus.textContent = '';
  loadTuning();
});
document.getElementById('closeTuningBtn').addEventListener('click', () => { tuningModal.style.display = 'none'; });
document.getElementById('applyTuningBtn').addEventListener('click', () => {
  const params = new URLSearchParams({
    adaptiveOffset: offsetInput.value,
    adaptiveRadius: radiusInput.value,
    minBlobArea: minAreaInput.value,
    maxBlobArea: maxAreaInput.value,
    dieSize: dieSizeInput.value,
    exposure: exposureInput.value
  });
  tuningStatus.textContent = 'Applying...';
  fetch('/tuning?' + params.toString()).then(r => r.json()).then(data => {
    applyTuningValues(data);
    tuningStatus.textContent = 'Applied.';
  }).catch(() => { tuningStatus.textContent = 'Error applying.'; });
});
document.getElementById('resetTuningBtn').addEventListener('click', () => {
  if (!confirm('Reset all detection tuning to defaults? This also overwrites your saved values.')) return;
  tuningStatus.textContent = 'Resetting...';
  fetch('/tuning?reset=1').then(r => r.json()).then(data => {
    applyTuningValues(data);
    tuningStatus.textContent = 'Reset to defaults.';
  }).catch(() => { tuningStatus.textContent = 'Error resetting.'; });
});
window.addEventListener('click', (e) => { if (e.target == tuningModal) tuningModal.style.display = 'none'; });
</script>
</body>
</html>
)HTML";

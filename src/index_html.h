// HTML content
const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Volume and Radio</title>
    <style>
        body {
            font-family: Arial, sans-serif;
            display: flex;
            flex-direction: column;
            align-items: center;
            justify-content: center;
            height: 100vh;
            margin: 0;
            padding: 10px;
            box-sizing: border-box;
            background-color: #121212;
            color: white;
        }
        .slider-container, .radio-container {
            text-align: center;
            margin-top: 20px;
            width: 100%;
        }
        .slider {
            width: 100%;
            max-width: 300px;
        }
        .value {
            margin-top: 10px;
            font-size: 1.2em;
        }
        .radio-buttons button, .custom-stream button, .playback-controls button {
            margin: 5px;
            padding: 10px 20px;
            font-size: 1em;
            border: none;
            border-radius: 5px;
            cursor: pointer;
            background-color: #333;
            color: white;
            transition: background-color 0.3s, transform 0.2s;
        }
        .radio-buttons button.active {
            background-color: green;
            color: white;
        }
        .playback-controls button.playing {
            background-color: #b71c1c;
        }
        .playback-controls button.stopped {
            background-color: #2e7d32;
        }
        .radio-buttons button:hover, .custom-stream button:hover, .playback-controls button:hover {
            background-color: #444;
        }
        .radio-buttons button:active, .custom-stream button:active, .playback-controls button:active {
            transform: scale(0.95);
        }
        .custom-stream {
            display: flex;
            justify-content: center;
            align-items: center;
            margin-top: 10px;
            width: 100%;
        }
        .custom-stream input {
            width: calc(100% - 95px); /* Adjusted for alignment with buttons */
            max-width: 300px;
            padding: 10px;
            font-size: 1em;
            border: 1px solid #333;
            border-radius: 5px;
            background-color: #333;
            color: white;
            margin-right: 10px;
        }
        .custom-stream button {
            width: 80px;
            padding: 10px;
            font-size: 1em;
            border: none;
            border-radius: 5px;
            cursor: pointer;
            background-color: #333;
            color: white;
            transition: background-color 0.3s, transform 0.2s;
        }
        h2 {
            font-size: 2em; /* Adjusted font size for consistency with Volume */
        }
    </style>
</head>
<body>
    <div class="slider-container">
        <h1>Volume</h1>
        <input type="range" min="0" max="100" value="20" class="slider" id="mySlider">
        <div class="value"><span id="sliderValue">20</span>%</div>
    </div>
    <div class="radio-container">
        <h2>Radio</h2>
        <div class="playback-controls">
            <button id="toggleBtn" onclick="togglePlayback()">Stop</button>
        </div>
        <div class="radio-buttons">
            <button id="radio1Btn" onclick="setStream('radio1')">Radio 1</button>
            <button id="radio2Btn" onclick="setStream('radio2')">Radio 2</button>
            <button id="radio3Btn" onclick="setStream('radio3')">Radio 3</button>
            <button id="radio4Btn" onclick="setStream('radio4')">Radio 4</button>
        </div>
        <div class="custom-stream">
            <input type="text" id="customStream" placeholder="Enter custom stream link">
            <button onclick="applyCustomStream()">Play</button>
        </div>
    </div>

    <script>
        const slider = document.getElementById('mySlider');
        const output = document.getElementById('sliderValue');
        const toggleBtn = document.getElementById('toggleBtn');

        const buttons = {
            radio1: document.getElementById('radio1Btn'),
            radio2: document.getElementById('radio2Btn'),
            radio3: document.getElementById('radio3Btn'),
            radio4: document.getElementById('radio4Btn')
        };

        let volumeTimeout = null;
        let lastSentVolume = null;
        let isDraggingSlider = false;

        function applyStatus(data) {
            if (!isDraggingSlider && typeof data.volume === 'number') {
                slider.value = data.volume;
                output.textContent = data.volume;
                lastSentVolume = String(data.volume);
            }
            updateActiveButton(data.playing ? data.station : null);
            toggleBtn.textContent = data.playing ? 'Stop' : 'Play';
            toggleBtn.classList.toggle('playing', !!data.playing);
            toggleBtn.classList.toggle('stopped', !data.playing);
        }

        async function fetchStatus() {
            const response = await fetch('/status');
            const data = await response.json();
            applyStatus(data);
        }

        async function togglePlayback() {
            const response = await fetch('/toggle', { method: 'POST' });
            const data = await response.json();
            applyStatus(data);
        }

        // Function to set the volume on the server
        async function setVolume(value) {
            const response = await fetch(`/setVolume?value=${value}`, { method: 'POST' });
            const data = await response.json();
            applyStatus(data);
        }

        // Function to set the radio stream on the server
        async function setStream(stream) {
            const response = await fetch(`/setStream?radio=${stream}`, { method: 'POST' });
            const data = await response.json();
            applyStatus(data);
        }

        // Function to apply custom stream
        async function applyCustomStream() {
            const customStream = document.getElementById('customStream').value.trim();
            if (!customStream) return;
            const response = await fetch(`/setCustomStream?link=${encodeURIComponent(customStream)}`, { method: 'POST' });
            const data = await response.json();
            applyStatus(data);
        }

        // Function to update the active button style
        function updateActiveButton(activeStream) {
            for (const key in buttons) {
                if (key === activeStream) {
                    buttons[key].classList.add('active');
                } else {
                    buttons[key].classList.remove('active');
                }
            }
        }

        slider.oninput = function() {
            isDraggingSlider = true;
            const val = this.value;
            output.textContent = val;
            clearTimeout(volumeTimeout);
            volumeTimeout = setTimeout(() => {
                if (val !== lastSentVolume) {
                    lastSentVolume = val;
                    setVolume(val);
                }
            }, 150);
        };

        slider.onchange = function() {
            isDraggingSlider = false;
            clearTimeout(volumeTimeout);
            const val = this.value;
            output.textContent = val;
            if (val !== lastSentVolume) {
                lastSentVolume = val;
                setVolume(val);
            }
        };

        // Initialize state on load and keep synced with Home Assistant / physical buttons
        fetchStatus();
        setInterval(fetchStatus, 5000);
    </script>
</body>
</html>
)rawliteral";
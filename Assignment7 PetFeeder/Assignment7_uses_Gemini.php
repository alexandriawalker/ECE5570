<?php
// connection to the database
$servername = "localhost";
$username = "DATABASE USR NAME";
$password = "PASSWORD";
$dbname = "DATABASE";
// If connection fails
$conn = new mysqli($servername, $username, $password, $dbname);
if ($conn->connect_error) {
  http_response_code(500);
  die("Connection failed: " . $conn->connect_error);
}

// Use the local time zone instead of the server's (change this to yours: America/Chicago, America/New_York, ...)
date_default_timezone_set('America/Los_Angeles');
$conn->query("SET time_zone = '" . date('P') . "'");   // MySQL session follows PHP, daylight saving included

// Gemini helpers (the API key is NOT in this file, see gemini_config.example.php)
require_once __DIR__ . '/gemini_helpers.php';
ensure_status_table($conn);   // makes the AnalysisStatus table (the yellow LED flag) if it is not there yet

// the ESP asks for the Gemini warning flag: send only a 1 or a 0 and stop
if (isset($_GET['status'])) {
  $row = $conn->query("SELECT warning FROM AnalysisStatus WHERE id = 1")->fetch_row();
  echo ($row && $row[0] == 1) ? "1" : "0";
  exit;
}

// the Analyze button on the webpage: ask Gemini about the last 20 feedings, answer with JSON and stop
// (POST only, so a page prefetch or a crawler cannot use up the Gemini quota)
if ($_SERVER['REQUEST_METHOD'] === 'POST' && isset($_POST['analyze'])) {
  header('Content-Type: application/json');
  header('Cache-Control: no-store');
  set_time_limit(65);
  echo json_encode(run_gemini_analysis($conn));
  exit;
}

// Parameters accepted from the ESP (POST). GET also works so you can test from the browser
$params = $_POST;
if (empty($params)) {
  $params = $_GET;
}

// Values accepted in the URL / POST (code 1 = ATE, code -1 = REFILL)
$limits = array(
  'duration' => array('min' => 1, 'max' => 3600, 'name' => 'duration (s)'),
  'ate'      => array('min' => 0, 'max' => 2000, 'name' => 'food weight (g)')
);
// an identical record that arrives again within this many seconds is a retransmit
$DUPLICATE_WINDOW_S = 15;

$message = "";
$status = 200;   // code sent back to the ESP: 200 stored, 409 duplicate, 400 invalid, 500 database error

// only run if the request contains feeding data
if (isset($params['duration']) || isset($params['ate']) || isset($params['code'])) {

  // if a key is missing, use false, and the checks below reject it
  $varDuration = isset($params['duration']) ? filter_var($params['duration'], FILTER_VALIDATE_INT) : false;
  $varAte      = isset($params['ate'])      ? filter_var($params['ate'], FILTER_VALIDATE_INT)      : false;
  $varCode     = isset($params['code'])     ? filter_var($params['code'], FILTER_VALIDATE_INT)     : false;

  // check everything; only insert if every check passes
  if ($varCode !== 1 && $varCode !== -1) {
    $message = "Error: code must be 1 (ATE) or -1 (REFILL). Data not accepted.";
    $status = 400;
  } elseif ($varCode === 1 && ($varDuration === false || $varDuration < $limits['duration']['min'] || $varDuration > $limits['duration']['max'])) {
    $message = "Error: " . $limits['duration']['name'] . " is missing or out of range. Data not accepted.";
    $status = 400;
  } elseif ($varCode === -1 && $varDuration !== -1) {
    $message = "Error: duration must be -1 for a REFILL. Data not accepted.";
    $status = 400;
  } elseif ($varAte === false || $varAte < $limits['ate']['min'] || $varAte > $limits['ate']['max']) {
    $message = "Error: " . $limits['ate']['name'] . " is missing or out of range. Data not accepted.";
    $status = 400;
  } elseif ($varCode === 1 && $varAte < 1) {
    $message = "Error: an ATE event must have at least 1 g eaten. Data not accepted.";
    $status = 400;
  } else {
    // everything is valid so far - check if the same record was just stored (ESP retry)
    $duplicate = $conn->query("SELECT id FROM FeedingEvents
                               WHERE duration_s = $varDuration AND ATE_g = $varAte AND code_ = $varCode
                               AND TS >= NOW() - INTERVAL $DUPLICATE_WINDOW_S SECOND");
    if ($duplicate && $duplicate->num_rows > 0) {
      $message = "Error: this record was already stored a moment ago. Data not accepted.";
      $status = 409;
    } else {
      // the database adds the date and time (TS) by itself
      $sql = "INSERT INTO FeedingEvents (duration_s, ATE_g, code_)
              VALUES ($varDuration, $varAte, $varCode)";
      if ($conn->query($sql) === TRUE) {
        $message = "New record created successfully";
        $status = 200;
      } else {
        $message = "Error: " . $conn->error;
        $status = 500;
      }
    }
  }
}

// send the status code back, the ESP reads it to know what happened
if ($message !== "") {
  http_response_code($status);
  // the ESP only needs the result, not the whole page
  if (strpos(isset($_SERVER['HTTP_USER_AGENT']) ? $_SERVER['HTTP_USER_AGENT'] : "", "ESP8266") !== false) {
    echo "<p><b>" . $message . "</b></p>";
    exit;
  }
}

// Pull Down Menu for the table, the graphs and the average speed
$periods = array('today' => 'Today', 'week' => 'Last 7 Days', 'all' => 'All Data');
$periodSql = array(
  'today' => "DATE(TS) = CURDATE()",
  'week'  => "DATE(TS) >= CURDATE() - INTERVAL 6 DAY",   // 7 calendar days, today included
  'all'   => "1 = 1"
);
$view = isset($_GET['view']) ? $_GET['view'] : "week";
// defaults to the last 7 days so the graphs show right away
if (!array_key_exists($view, $periods)) {
  $view = "week";
}

// total grams eaten and total seconds eating (ATE events only, REFILL is code -1)
function get_totals($conn, $where) {
  $result = $conn->query("SELECT COALESCE(SUM(ATE_g), 0) AS grams, COALESCE(SUM(duration_s), 0) AS seconds
                          FROM FeedingEvents WHERE code_ = 1 AND $where");
  $row = $result ? $result->fetch_assoc() : array('grams' => 0, 'seconds' => 0);
  return array((float)$row['grams'], (float)$row['seconds']);
}

// Feeding statistics
list($todayG, $todayS) = get_totals($conn, $periodSql['today']);
list($weekG, $weekS)   = get_totals($conn, $periodSql['week']);
list($viewG, $viewS)   = get_totals($conn, $periodSql[$view]);

$totalToday  = $todayG;                                    // g
$speedToday  = $todayS > 0 ? $todayG / $todayS : 0;        // g/sec
$avgDaily    = $weekG / 7;                                 // g/day over the last 7 calendar days
$speedPeriod = $viewS > 0 ? $viewG / $viewS : 0;           // g/sec for the selected period

// data for the graphs, sorted by time (ATE events only, REFILL is not shown)
$chartLabels = array();
$chartAte = array();
$chartDuration = array();
$resultChart = $conn->query("SELECT DATE_FORMAT(TS, '%m-%d %H:%i') AS label, duration_s, ATE_g
                             FROM FeedingEvents
                             WHERE code_ = 1 AND " . $periodSql[$view] . "
                             ORDER BY TS");
if ($resultChart) {
  while ($row = $resultChart->fetch_assoc()) {
    $chartLabels[] = $row['label'];
    $chartAte[] = (int)$row['ATE_g'];
    $chartDuration[] = (int)$row['duration_s'];
  }
}

// the events for the selected period, newest first
$resultData = $conn->query("SELECT id, TS, duration_s, ATE_g, code_ FROM FeedingEvents
                            WHERE " . $periodSql[$view] . " ORDER BY TS DESC");
?>

<!-- HTML for the tables -->
<html>
<head>
  <title>Assignment 7 - Smart Pet Feeding</title>
  <!-- The page refreshes every 30 seconds so new data shows up (script at the bottom).
       It pauses while a Gemini analysis is on the screen so the result does not disappear. -->
  <style>
    body { text-align: center; font-family: Arial; }
    table { margin: auto; border-collapse: collapse; }
    th, td { border: 1px solid gray; padding: 5px; }
    th { background-color: lightgreen; }
    .chart-container { width: 640px; max-width: 95%; margin: auto; }
    #aiBox { width: 640px; max-width: 95%; margin: 12px auto; padding: 10px; border: 1px solid gray; border-radius: 8px; text-align: left; display: none; }
    #aiBox.ok { background: #f3fbf3; }
    #aiBox.warn { background: #fff4e5; }
    #aiBox.err { background: #fdecea; }
    #aiBox.wait { background: #f2f2f2; }
    #aiBadge { display: inline-block; padding: 3px 10px; border-radius: 12px; font-weight: bold; color: white; }
    #aiBadge.normal { background: #2e7d32; }
    #aiBadge.unusual { background: #c62828; }
    #aiNote, #aiCode { font-size: 0.85em; color: #555; }
    #aiButton { font-size: 1em; padding: 8px 18px; border-radius: 6px; cursor: pointer; }
  </style>
</head>
<body>

<h1>Assignment 7 - Smart Pet Feeding &amp; Health Monitoring</h1>

<!-- This will list if the data was successfully put in the table, or if it was rejected -->
<?php if ($message !== "") { echo "<p><b>" . $message . "</b></p>"; } ?>

<h3>Feeding Statistics</h3>
<table>
  <tr>
    <th>Statistic</th>
    <th>Value</th>
  </tr>
  <tr><td>Total Consumption Today</td><td><?php echo round($totalToday, 1); ?> g</td></tr>
  <tr><td>Consumption Speed Today</td><td><?php echo round($speedToday, 2); ?> g/sec</td></tr>
  <tr><td>Average Daily Consumption (7 days)</td><td><?php echo round($avgDaily, 1); ?> g/day</td></tr>
  <tr><td>Average Consumption Speed (<?php echo htmlspecialchars($periods[$view]); ?>)</td><td><?php echo round($speedPeriod, 2); ?> g/sec</td></tr>
</table>

<!-- The pull down menu on the website itself -->
<h3>Select Period to View</h3>
<form method="get">
  <select name="view" onchange="this.form.submit()">
    <?php
    foreach ($periods as $key => $name) {
      $sel = ($view == $key) ? "selected" : "";
      echo "<option value=\"" . $key . "\" $sel>" . $name . "</option>";
    }
    ?>
  </select>
</form>

<?php if (count($chartLabels) == 0) { ?>
<p>No feeding data for this period.</p>
<?php } else { ?>

<!-- The ChartJS section: both graphs use the same time labels -->
<div class="chart-container">
  <canvas id="ateCanvas"></canvas>
</div>
<div class="chart-container">
  <canvas id="durationCanvas"></canvas>
</div>

<!-- Chart.js must come first -->
<script src="https://cdnjs.cloudflare.com/ajax/libs/Chart.js/3.7.1/chart.min.js"></script>
<script>
// the data for the period chosen in the pull down menu gets put here
var x_axis = <?php echo json_encode($chartLabels); ?>;
var y_ate = <?php echo json_encode($chartAte); ?>;
var y_duration = <?php echo json_encode($chartDuration); ?>;

// Chart colors and the graph section (same x_axis for both so they line up)
function makeBar(canvasId, title, label, color, data, yTitle) {
  return new Chart(document.getElementById(canvasId), {
    type: 'bar',
    data: {
      labels: x_axis,
      datasets: [{
        label: label,
        backgroundColor: color,
        borderColor: 'rgba(200, 200, 200, 0.75)',
        data: data
      }]
    },
    options: {
      plugins: {
        title: { display: true, text: title }
      },
      scales: {
        x: { title: { display: true, text: 'Time of feeding' } },
        y: { beginAtZero: true, title: { display: true, text: yTitle } }
      }
    }
  });
}

var ateGraph = makeBar('ateCanvas', 'Food Consumed Over Time', 'Food consumed (g)', 'rgba(0, 126, 8, 1)', y_ate, 'Food consumed (g)');
var durationGraph = makeBar('durationCanvas', 'Feeding Duration Over Time', 'Duration (s)', 'rgba(0, 90, 220, 1)', y_duration, 'Duration (s)');
</script>

<?php } ?>

<!-- Gemini AI analysis: the button asks the PHP server, the PHP server asks Gemini (the ESP8266 is not involved) -->
<h3>Gemini AI Analysis</h3>
<p>Compares the latest feeding with the previous feedings (last 20 records).</p>
<button id="aiButton" type="button" onclick="runAnalysis()">Analyze</button>
<div id="aiBox">
  <p id="aiStatusLine" style="margin-top:0"></p>
  <p id="aiText"></p>
  <table id="aiTable">
    <tr><th>Measurement</th><th>Previous Average</th><th>Latest Event</th></tr>
    <tr><td>Eating Duration</td><td id="aiDurAvg"></td><td id="aiDurLat"></td></tr>
    <tr><td>Food Consumed (ATE)</td><td id="aiAteAvg"></td><td id="aiAteLat"></td></tr>
    <tr><td>Eating Speed</td><td id="aiSpdAvg"></td><td id="aiSpdLat"></td></tr>
  </table>
  <p id="aiNote"></p>
  <p id="aiCode"></p>
</div>

<h3>Feeding Events - <?php echo htmlspecialchars($periods[$view]); ?></h3>
<table>
  <tr>
    <th>event_id</th>
    <th>timestamp</th>
    <th>duration_s</th>
    <th>ATE_g</th>
    <th>code</th>
    <th>event</th>
  </tr>
  <?php
  if ($resultData) {
    while ($row = $resultData->fetch_assoc()) {
      echo "<tr>";
      echo "<td>" . $row['id'] . "</td>";
      echo "<td>" . $row['TS'] . "</td>";
      echo "<td>" . $row['duration_s'] . "</td>";
      echo "<td>" . $row['ATE_g'] . "</td>";
      echo "<td>" . $row['code_'] . "</td>";
      echo "<td>" . ($row['code_'] == -1 ? "REFILL" : "ATE") . "</td>";
      echo "</tr>";
    }
  }
  ?>
</table>

<script>
// refresh every 30 seconds so new data shows up, unless an analysis is being shown
var autoRefresh = true;
setTimeout(function () {
  if (autoRefresh) { location.href = '?view=<?php echo urlencode($view); ?>'; }
}, 30000);

function setText(id, text) { document.getElementById(id).textContent = text; }

function showBox(kind) {
  var box = document.getElementById('aiBox');
  box.className = kind;
  box.style.display = 'block';
}

// the Analyze button
function runAnalysis() {
  var button = document.getElementById('aiButton');
  autoRefresh = false;                 // keep the result on the screen
  button.disabled = true;
  showBox('wait');
  document.getElementById('aiTable').style.display = 'none';
  setText('aiStatusLine', 'Asking Gemini... this can take up to 60 seconds.');
  setText('aiText', '');
  setText('aiNote', '');
  setText('aiCode', '');

  var controller = (typeof AbortController !== 'undefined') ? new AbortController() : null;
  var timer = setTimeout(function () { if (controller) { controller.abort(); } }, 60000);

  fetch(window.location.pathname, {
    method: 'POST',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: 'analyze=1',
    signal: controller ? controller.signal : undefined
  })
  .then(function (r) { return r.json(); })
  .then(function (d) { showAnalysis(d); })
  .catch(function () {
    showAnalysis({ ok: false, message: 'AI analysis is currently unavailable. Please try again.', code: 'no_reply' });
  })
  .then(function () {
    clearTimeout(timer);
    setTimeout(function () { button.disabled = false; }, 5000);   // short pause so it cannot be spammed
  });
}

function showAnalysis(d) {
  if (!d || d.ok !== true) {
    showBox('err');
    document.getElementById('aiTable').style.display = 'none';
    setText('aiStatusLine', '');
    setText('aiText', (d && d.message) ? d.message : 'AI analysis is currently unavailable. Please try again.');
    setText('aiNote', 'The graphs and the database are not affected.');
    setText('aiCode', (d && d.code) ? 'Details: ' + d.code : '');
    return;
  }
  var unusual = (d.status === 'UNUSUAL');
  showBox(unusual ? 'warn' : 'ok');
  var line = document.getElementById('aiStatusLine');
  line.textContent = 'Status: ';
  var badge = document.createElement('span');
  badge.id = 'aiBadge';
  badge.className = unusual ? 'unusual' : 'normal';
  badge.textContent = d.status;
  line.appendChild(badge);
  setText('aiText', d.analysis);

  var a = d.numbers.average, l = d.numbers.latest;
  setText('aiDurAvg', a.duration.toFixed(1) + ' sec');
  setText('aiDurLat', l.duration.toFixed(0) + ' sec');
  setText('aiAteAvg', a.ate.toFixed(1) + ' g');
  setText('aiAteLat', l.ate.toFixed(0) + ' g');
  setText('aiSpdAvg', a.speed.toFixed(2) + ' g/sec');
  setText('aiSpdLat', l.speed.toFixed(2) + ' g/sec');
  document.getElementById('aiTable').style.display = 'table';

  setText('aiNote', 'Latest feeding: ' + d.numbers.latest_time + ', compared with the ' + d.numbers.previous_count +
          ' earlier feedings (answered by ' + d.model + '). Yellow LED on the feeder: ' + (unusual ? 'BLINKING (warning sent).' : 'OFF (normal).') +
          ' Auto-refresh is paused while this is shown; reload the page to resume it.');
  setText('aiCode', '');
}
</script>

</body>
</html>

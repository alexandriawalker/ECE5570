<?php
// gemini_helpers.php - everything the PHP server needs to ask Gemini about the feeding data.
// Only the PHP server talks to Gemini. The ESP8266 never does.

// ---------------------------------------------------------------------------
// Settings. gemini_config.php is looked for ONE folder ABOVE the website folder first
// (outside the public web folder, so nobody can download it), then next to this file.
// ---------------------------------------------------------------------------
function gemini_load_config() {
  $cfg = array(
    'api_key'           => '',
    'model'             => 'gemini-3.8-flash',   // change here if Google retires this name
    'temperature'       => 0.2,                  // low = consistent, factual answers
    'max_output_tokens' => 2048,                 // room for the short answer AND any thinking tokens
    'thinking_level'    => 'low',                // '' = do not send (use for models without thinkingLevel)
    'fallback_models'   => array('gemini-3.6-flash', 'gemini-3.5-flash'),   // tried in order if 'model' is overloaded
    'timeout_s'         => 15,                   // time allowed for ONE model to answer
    'total_timeout_s'   => 38,                   // time allowed for all attempts together
    'connect_timeout_s' => 8,                    // time allowed just to reach Google
    'force_ipv4'        => true,                 // fixes hosts with a broken IPv6 route to Google
    'base_url'          => 'https://generativelanguage.googleapis.com/v1beta'
  );
  $paths = array(dirname(__DIR__) . '/gemini_config.php', __DIR__ . '/gemini_config.php');
  foreach ($paths as $p) {
    if (is_file($p)) {
      $loaded = include $p;
      if (is_array($loaded)) {
        $cfg = array_merge($cfg, $loaded);
        break;
      }
    }
  }
  if ($cfg['api_key'] === '') {                  // last choice: a server environment variable
    $env = getenv('GEMINI_API_KEY');
    if ($env) {
      $cfg['api_key'] = $env;
    }
  }
  return $cfg;
}

// ---------------------------------------------------------------------------
// The numbers. PHP does the arithmetic so Gemini only has to interpret it.
// $rows = valid ATE records, NEWEST FIRST: array('TS' => ..., 'duration_s' => ..., 'ATE_g' => ...)
// Returns null when there is no "previous" data to compare with.
// ---------------------------------------------------------------------------
function pct_diff($latest, $average) {
  if ($average == 0) {
    return null;
  }
  return ($latest - $average) / $average * 100.0;
}

function build_feeding_stats($rows) {
  if (count($rows) < 2) {
    return null;                                 // need the latest feeding plus at least one earlier one
  }
  $latest   = $rows[0];
  $previous = array_slice($rows, 1);
  $n = count($previous);

  $sumDur = 0.0; $sumAte = 0.0;
  $minDur = null; $maxDur = null; $minAte = null; $maxAte = null;
  foreach ($previous as $r) {
    $d = (float)$r['duration_s'];
    $a = (float)$r['ATE_g'];
    $sumDur += $d;
    $sumAte += $a;
    $minDur = ($minDur === null || $d < $minDur) ? $d : $minDur;
    $maxDur = ($maxDur === null || $d > $maxDur) ? $d : $maxDur;
    $minAte = ($minAte === null || $a < $minAte) ? $a : $minAte;
    $maxAte = ($maxAte === null || $a > $maxAte) ? $a : $maxAte;
  }
  $avgDur   = $sumDur / $n;
  $avgAte   = $sumAte / $n;
  $avgSpeed = $sumDur > 0 ? $sumAte / $sumDur : 0.0;   // total food / total time, same as the page statistic

  $latDur   = (float)$latest['duration_s'];
  $latAte   = (float)$latest['ATE_g'];
  $latSpeed = $latDur > 0 ? $latAte / $latDur : 0.0;

  // every record, oldest first, so the model can see trends
  $list = array();
  foreach (array_reverse($rows) as $r) {
    $d = (float)$r['duration_s'];
    $a = (float)$r['ATE_g'];
    $list[] = array('time' => $r['TS'], 'duration' => $d, 'ate' => $a, 'speed' => $d > 0 ? $a / $d : 0.0);
  }

  return array(
    'count_total'    => count($rows),
    'count_previous' => $n,
    'latest' => array('time' => $latest['TS'], 'duration' => $latDur, 'ate' => $latAte, 'speed' => $latSpeed),
    'average' => array('duration' => $avgDur, 'ate' => $avgAte, 'speed' => $avgSpeed),
    'range' => array('duration_min' => $minDur, 'duration_max' => $maxDur, 'ate_min' => $minAte, 'ate_max' => $maxAte),
    'diff_pct' => array(
      'duration' => pct_diff($latDur, $avgDur),
      'ate'      => pct_diff($latAte, $avgAte),
      'speed'    => pct_diff($latSpeed, $avgSpeed)
    ),
    'records' => $list
  );
}

function fmt_pct($p) {
  return $p === null ? 'n/a' : sprintf('%+.0f%%', $p);
}

// ---------------------------------------------------------------------------
// The prompt (system instruction + user prompt). This exact text is what is sent to Gemini.
// ---------------------------------------------------------------------------
function gemini_system_instruction() {
  return "You are a pet-feeding monitor assistant. A smart food bowl records every time a cat eats. "
       . "You compare the cat's most recent feeding with its earlier feedings and write a short report for the owner. "
       . "You are not a veterinarian and must not diagnose anything. You may say that a change could be a possible concern "
       . "and suggest continuing to monitor it or contacting a vet if it keeps happening.\n"
       . "Rules:\n"
       . "1. Use ONLY the numbers you are given. Never invent data.\n"
       . "2. Compare the latest feeding with the previous average for all three measurements: eating duration (seconds), "
       . "food consumed (grams) and eating speed (grams per second), and quote the numbers.\n"
       . "3. Look at the whole list of records for a trend, for example a steady decrease or a sudden jump, and mention it if there is one.\n"
       . "4. status is \"UNUSUAL\" if the latest duration, food consumed or eating speed differs from the previous average by more than "
       . GEMINI_UNUSUAL_PCT . "% (the percent differences are provided). Otherwise status is \"NORMAL\". A big decrease in food consumed is a possible concern.\n"
       . "5. The analysis is 3 to 5 short sentences, under 90 words, in plain everyday language. Say whether the latest feeding looks "
       . "normal or unusual, explain the main differences, and end with a short suggestion.\n"
       . "6. Reply with ONLY a JSON object in exactly this form and nothing else: "
       . "{\"status\": \"NORMAL\" or \"UNUSUAL\", \"analysis\": \"your analysis text\"}";
}

function gemini_user_prompt($s) {
  $l = $s['latest'];
  $a = $s['average'];
  $r = $s['range'];
  $d = $s['diff_pct'];

  $t  = "Here are the cat's last " . $s['count_total'] . " feeding records. The most recent feeding is the LAST one in the list.\n\n";
  $t .= "LATEST FEEDING (" . $l['time'] . "):\n";
  $t .= sprintf("- Eating duration: %.0f s\n- Food consumed: %.0f g\n- Eating speed: %.2f g/s\n\n", $l['duration'], $l['ate'], $l['speed']);
  $t .= "AVERAGE OF THE " . $s['count_previous'] . " PREVIOUS FEEDINGS:\n";
  $t .= sprintf("- Eating duration: %.1f s (range %.0f to %.0f s)\n", $a['duration'], $r['duration_min'], $r['duration_max']);
  $t .= sprintf("- Food consumed: %.1f g (range %.0f to %.0f g)\n", $a['ate'], $r['ate_min'], $r['ate_max']);
  $t .= sprintf("- Eating speed: %.2f g/s\n\n", $a['speed']);
  $t .= "DIFFERENCE OF THE LATEST FEEDING FROM THE PREVIOUS AVERAGE:\n";
  $t .= "- Eating duration: " . fmt_pct($d['duration']) . "\n";
  $t .= "- Food consumed: " . fmt_pct($d['ate']) . "\n";
  $t .= "- Eating speed: " . fmt_pct($d['speed']) . "\n\n";
  $t .= "ALL RECORDS, OLDEST FIRST (time, duration in s, food consumed in g, speed in g/s):\n";
  $i = 1;
  foreach ($s['records'] as $rec) {
    $t .= sprintf("%d. %s, %.0f s, %.0f g, %.2f g/s%s\n", $i, $rec['time'], $rec['duration'], $rec['ate'], $rec['speed'],
                  ($i == count($s['records'])) ? "  <- LATEST" : "");
    $i++;
  }
  $t .= "\nCompare the latest feeding with the previous average and reply with the JSON object.";
  return $t;
}

// ---------------------------------------------------------------------------
// The API call. Returns array('ok' => bool, 'body' => string, 'code' => string)
// The key goes in the x-goog-api-key header (never in the URL, so it cannot end up in a server log).
// ---------------------------------------------------------------------------
function gemini_generate($cfg, $system, $user) {
  if ($cfg['api_key'] === '') {
    return array('ok' => false, 'body' => '', 'code' => 'no_key');
  }
  if (!function_exists('curl_init')) {
    return array('ok' => false, 'body' => '', 'code' => 'no_curl');
  }
  if (!preg_match('/^[A-Za-z0-9._-]+$/', (string)$cfg['model'])) {
    return array('ok' => false, 'body' => '', 'code' => 'bad_model_name');
  }

  $gen = array(
    'temperature'      => (float)$cfg['temperature'],
    'maxOutputTokens'  => (int)$cfg['max_output_tokens'],
    'responseMimeType' => 'application/json'
  );
  if ($cfg['thinking_level'] !== '') {
    $gen['thinkingConfig'] = array('thinkingLevel' => $cfg['thinking_level']);
  }
  $payload = json_encode(array(
    'systemInstruction' => array('parts' => array(array('text' => $system))),
    'contents'          => array(array('role' => 'user', 'parts' => array(array('text' => $user)))),
    'generationConfig'  => $gen
  ));

  $url = rtrim($cfg['base_url'], '/') . '/models/' . $cfg['model'] . ':generateContent';
  $ch = curl_init($url);
  curl_setopt_array($ch, array(
    CURLOPT_POST           => true,
    CURLOPT_POSTFIELDS     => $payload,
    CURLOPT_HTTPHEADER     => array('Content-Type: application/json', 'x-goog-api-key: ' . $cfg['api_key']),
    CURLOPT_RETURNTRANSFER => true,
    CURLOPT_CONNECTTIMEOUT => (int)$cfg['connect_timeout_s'],
    CURLOPT_TIMEOUT        => (int)$cfg['timeout_s']
  ));
  if (!empty($cfg['force_ipv4'])) {
    curl_setopt($ch, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
  }
  $body = curl_exec($ch);
  $errno = curl_errno($ch);
  $http = (int)curl_getinfo($ch, CURLINFO_HTTP_CODE);
  $connectTime = (float)curl_getinfo($ch, CURLINFO_CONNECT_TIME);
  $totalTime = (float)curl_getinfo($ch, CURLINFO_TOTAL_TIME);
  curl_close($ch);

  if ($errno !== 0 || $body === false) {
    $code = 'curl_' . $errno;
    if ($errno === 28) {                         // timed out: say WHERE it got stuck
      $code = ($connectTime <= 0) ? 'curl_28_connect'    // never reached Google (host blocks it / DNS / IPv6)
                                  : 'curl_28_slow';      // reached Google but no answer in time
    }
    error_log('[pet-gemini] cURL error ' . $errno . ' (' . $code . '), connect ' . round($connectTime, 2) . ' s, total ' . round($totalTime, 2) . ' s');
    return array('ok' => false, 'body' => '', 'code' => $code);
  }
  if ($http !== 200) {
    error_log('[pet-gemini] HTTP ' . $http . ': ' . substr((string)$body, 0, 300));   // the key is never in the body
    return array('ok' => false, 'body' => '', 'code' => 'http_' . $http);
  }
  return array('ok' => true, 'body' => $body, 'code' => '');
}

// pull the answer text out of Gemini's reply. Returns array(text or null, code)
function gemini_extract_text($body) {
  $d = json_decode($body, true);
  if (!is_array($d)) {
    return array(null, 'bad_response');
  }
  if (isset($d['promptFeedback']['blockReason'])) {
    return array(null, 'blocked');
  }
  if (!isset($d['candidates'][0])) {
    return array(null, 'no_candidates');
  }
  $cand = $d['candidates'][0];
  if (isset($cand['finishReason']) && $cand['finishReason'] !== 'STOP') {
    return array(null, 'finish_' . strtolower($cand['finishReason']));   // for example MAX_TOKENS = cut off
  }
  $text = '';
  if (isset($cand['content']['parts']) && is_array($cand['content']['parts'])) {
    foreach ($cand['content']['parts'] as $part) {
      if (!empty($part['thought'])) {
        continue;                                // skip thinking summaries
      }
      if (isset($part['text'])) {
        $text .= $part['text'];
      }
    }
  }
  $text = trim($text);
  return $text === '' ? array(null, 'empty') : array($text, '');
}

// turn the answer text into array('status' => 'NORMAL'|'UNUSUAL', 'analysis' => '...') or null
function gemini_parse_analysis($text) {
  $text = trim($text);
  $text = preg_replace('/^```(?:json)?\s*/i', '', $text);   // in case the model wrapped it in a code fence
  $text = preg_replace('/\s*```$/', '', $text);
  $j = json_decode($text, true);
  if (!is_array($j) && preg_match('/\{.*\}/s', $text, $m)) {
    $j = json_decode($m[0], true);
  }
  if (!is_array($j) || !isset($j['status']) || !isset($j['analysis']) || !is_string($j['analysis']) || !is_string($j['status'])) {
    return null;
  }
  $status = strtoupper(trim($j['status']));
  if ($status !== 'NORMAL' && $status !== 'UNUSUAL') {
    return null;
  }
  $analysis = trim(preg_replace('/\s+/', ' ', strip_tags($j['analysis'])));
  if (strlen($analysis) < 10) {
    return null;
  }
  if (strlen($analysis) > 1200) {
    $analysis = substr($analysis, 0, 1200) . '...';
  }
  return array('status' => $status, 'analysis' => $analysis);
}

function gemini_fail($code, $message = GEMINI_FRIENDLY_ERROR) {
  return array('ok' => false, 'code' => $code, 'message' => $message);
}

// ---------------------------------------------------------------------------
// The whole analysis for a list of records (newest first). No database in here, so it can be tested alone.
// ---------------------------------------------------------------------------
function gemini_analyze_rows($rows, $cfg) {
  $stats = build_feeding_stats($rows);
  if ($stats === null) {
    return gemini_fail('not_enough_data', 'Not enough feeding data yet. At least 2 feeding events (code +1) are needed.');
  }

  // try the main model first; if Google says it is overloaded / rate limited / too slow, try the next one
  $models = array_merge(array($cfg['model']), is_array($cfg['fallback_models']) ? $cfg['fallback_models'] : array());
  $retryable = array('http_429', 'http_500', 'http_502', 'http_503', 'http_504', 'http_404', 'curl_28_slow', 'curl_56');
  $deadline = microtime(true) + (float)$cfg['total_timeout_s'];
  $system = gemini_system_instruction();
  $userPrompt = gemini_user_prompt($stats);
  $r = array('ok' => false, 'body' => '', 'code' => 'no_model');
  $used = '';
  foreach ($models as $i => $m) {
    $left = $deadline - microtime(true);
    if ($i > 0 && $left < 4) {
      break;                                     // not enough time left for another attempt
    }
    $c = $cfg;
    $c['model'] = $m;
    $c['timeout_s'] = max(1, min((int)$cfg['timeout_s'], (int)floor($left)));
    $r = gemini_generate($c, $system, $userPrompt);
    $used = $m;
    if ($r['ok'] || !in_array($r['code'], $retryable)) {
      break;
    }
    error_log('[pet-gemini] ' . $m . ' failed (' . $r['code'] . '), trying the next model');
  }
  if (!$r['ok']) {
    return gemini_fail($r['code']);
  }
  list($text, $code) = gemini_extract_text($r['body']);
  if ($text === null) {
    error_log('[pet-gemini] unusable reply: ' . $code);
    return gemini_fail($code);
  }
  $parsed = gemini_parse_analysis($text);
  if ($parsed === null) {
    error_log('[pet-gemini] reply was not the expected JSON: ' . substr($text, 0, 200));
    return gemini_fail('bad_json');
  }

  return array(
    'ok'       => true,
    'model'    => $used,                         // which model actually answered
    'status'   => $parsed['status'],
    'analysis' => $parsed['analysis'],
    'numbers'  => array(                         // the table on the page uses PHP's numbers, not the AI's
      'previous_count' => $stats['count_previous'],
      'latest_time'    => $stats['latest']['time'],
      'latest'         => $stats['latest'],
      'average'        => $stats['average']
    )
  );
}

// ---------------------------------------------------------------------------
// Minimum gap between two Gemini calls (protects the free quota from double clicks and refresh loops).
// ---------------------------------------------------------------------------
function gemini_cooldown_ok($minSeconds = 8) {
  $file = sys_get_temp_dir() . '/pet_gemini_last_call.txt';
  $now = time();
  $last = is_file($file) ? (int)@file_get_contents($file) : 0;
  if ($now - $last < $minSeconds) {
    return false;
  }
  @file_put_contents($file, (string)$now);
  return true;
}

// ---------------------------------------------------------------------------
// Database side: read the last 20 ATE records, analyze, and set the flag the ESP8266 polls (yellow LED).
// ---------------------------------------------------------------------------
function ensure_status_table($conn) {
  $conn->query("CREATE TABLE IF NOT EXISTS AnalysisStatus (
                  id TINYINT UNSIGNED NOT NULL PRIMARY KEY,
                  warning TINYINT NOT NULL DEFAULT 0,
                  updated TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP
                )");
  $conn->query("INSERT IGNORE INTO AnalysisStatus (id, warning) VALUES (1, 0)");
}

function run_gemini_analysis($conn) {
  if (!gemini_cooldown_ok()) {
    return gemini_fail('too_fast', 'Please wait a few seconds before analyzing again.');
  }
  $cfg = gemini_load_config();

  $rows = array();
  $res = $conn->query("SELECT TS, duration_s, ATE_g FROM FeedingEvents
                       WHERE code_ = 1 ORDER BY TS DESC, id DESC LIMIT " . (int)GEMINI_RECORD_COUNT);
  if ($res) {
    while ($row = $res->fetch_assoc()) {
      $rows[] = $row;
    }
  }

  $result = gemini_analyze_rows($rows, $cfg);

  if ($result['ok']) {                           // UNUSUAL -> the ESP8266 blinks the yellow LED, NORMAL -> off
    $warn = ($result['status'] === 'UNUSUAL') ? 1 : 0;
    $conn->query("UPDATE AnalysisStatus SET warning = $warn WHERE id = 1");
  }
  return $result;
}

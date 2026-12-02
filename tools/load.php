<?php

// Loads tools/load/server.gaz with wrk and checks its answers with tools/load/check.go:
//   php tools/load.php [SECONDS = 10] [FILTER]
// Each case starts a server of WORKERS workers of its own, so one case's connections can't
// slow the next, and stops it after. The throughput cases are the ones docs/http.md quotes:
// keep-alive at 4, 16 and 64 connections, a connection per request, a small app's handler,
// 16 connections with 1000 idle ones in the master's table, and TLS. The check cases fail the
// run on any wrong answer or error, as does an idle connection held that the server closes, and the ones "checked while" something happens do it with the
// pool changing under the load: workers recycling at max_requests, killed, ended by a handler's
// exit() or its deadline, and the master reloading. Those allow one lost connection per worker
// killed and none otherwise, show what the master logged, and fail on a line it should never
// write. Every case fails if a process of its server outlives its stop. Numbers depend on the
// machine, so nothing here is a test;
// wrk and go must be on the path. On one machine the client shares the cores with the server,
// so wrk runs two threads whatever the connections: over TLS, one per four connections (16 at
// 64) took cores from the workers on six and measured 9000 a second with read errors where two
// measured 16000 with none.

chdir(dirname(__DIR__));

const WORKERS = 4;
const HELD = 1000;
const LOG = 'vm/build/load/server.log';
// A worker killed younger than this could be one that hasn't accepted yet, which stops the pool
const KILLABLE_AGE = 1.5;
const KILL_EVERY = 0.3;
const HANDLER_EVERY = 0.4;
const RELOAD_EVERY = 1.5;
const RELOAD_LIMIT = 15.0;
// The handler_timeout of the cases whose handlers overrun, and how long an answer may take to come
const HANDLER_TIMEOUT = 1;
const ANSWER_LIMIT = 4.0;
// The master's STOP_GRACE and SETTLE, and some room
const STOP_LIMIT = 15.0;
// Lines the master writes only when something is wrong
const NEVER_LOGGED = '/never sends|; stopping|cannot |failed/';

$seconds = (int) ($argv[1] ?? 10);
$filter = $argv[2] ?? null;
foreach (['wrk', 'go'] as $tool) {
    if (trim((string) shell_exec('command -v '.$tool.' 2>/dev/null')) === '') {
        fwrite(STDERR, "load.php needs {$tool} on the path\n");
        exit(1);
    }
}
passthru('make -s -C vm', $code);
@mkdir('vm/build/load', 0777, true);
passthru('go build -o vm/build/load/check tools/load/check.go', $built);
if ($code !== 0 || $built !== 0) {
    exit(1);
}

$cases = [
    'keep-alive, 4 connections' => ['wrk' => 4],
    'keep-alive, 16 connections' => ['wrk' => 16],
    'keep-alive, 64 connections' => ['wrk' => 64],
    'a connection per request, 16' => ['wrk' => 16, 'close' => true],
    'a small app (/app), 16' => ['wrk' => 16, 'path' => '/app'],
    '16 with '.HELD.' idle connections held' => ['wrk' => 16, 'hold' => HELD],
    'TLS keep-alive, 4' => ['wrk' => 4, 'tls' => true],
    'TLS keep-alive, 16' => ['wrk' => 16, 'tls' => true],
    'TLS keep-alive, 64' => ['wrk' => 64, 'tls' => true],
    'every answer checked, 16' => ['check' => 16],
    'every answer checked, 64' => ['check' => 64],
    'every answer checked over TLS, 16' => ['check' => 16, 'tls' => true],
    'checked while workers recycle, 16' => ['check' => 16, 'server' => ['max_requests=500']],
    'checked while workers are killed, 16' => ['check' => 16, 'chaos' => ['kill']],
    'checked while handlers end workers, 16' => ['check' => 16, 'chaos' => ['handlers'], 'server' => ['handler_timeout='.HANDLER_TIMEOUT]],
    'checked while reloading, 16' => ['check' => 16, 'chaos' => ['reload']],
    'checked with '.HELD.' idle held, 16' => ['check' => 16, 'hold' => HELD],
    'reloading with '.HELD.' idle held, 16' => ['check' => 16, 'chaos' => ['reload'], 'hold' => HELD],
    'checked while reloading over TLS, 16' => ['check' => 16, 'chaos' => ['reload'], 'tls' => true],
    'checked while all of it, 64' => ['check' => 64, 'chaos' => ['kill', 'handlers', 'reload'], 'server' => ['max_requests=5000', 'handler_timeout='.HANDLER_TIMEOUT]],
    'checked while all of it, TLS, 64' => ['check' => 64, 'chaos' => ['kill', 'handlers', 'reload'], 'server' => ['max_requests=5000', 'handler_timeout='.HANDLER_TIMEOUT], 'tls' => true],
];
if ($filter !== null) {
    $cases = array_filter($cases, fn ($name) => str_contains($name, $filter), ARRAY_FILTER_USE_KEY);
}

// A port nothing listens on now
$freePort = function (): int {
    $socket = stream_socket_server('tcp://127.0.0.1:0');
    $port = (int) substr(strrchr(stream_socket_get_name($socket, false), ':'), 1);
    fclose($socket);

    return $port;
};

// Starts the server and waits until it accepts; its stderr (the master's lines) goes to a log
$start = function (int $port, bool $tls, array $words): mixed {
    $command = ['bin/gaz', 'tools/load/server.gaz', (string) $port, (string) WORKERS, ...($tls ? ['tls'] : []), ...$words];
    $server = proc_open($command, [['file', '/dev/null', 'r'], ['file', '/dev/null', 'w'], ['file', LOG, 'a']], $pipes);
    for ($tries = 0; $tries < 100; $tries++) {
        $probe = @stream_socket_client("tcp://127.0.0.1:{$port}", $errno, $error, 0.1);
        if ($probe !== false) {
            fclose($probe);

            return $server;
        }
        usleep(50_000);
    }
    throw new RuntimeException('the server did not start; see '.LOG);
};

/*
 * What the master and the idle connections' holder have written to the log so far. It also takes
 * an access line for every request, megabytes of them, so only what is new is read each time and
 * only those lines are kept.
 */
$read = 0;
$kept = '';
$notes = function () use (&$read, &$kept): string {
    $new = (string) file_get_contents(LOG, false, null, $read);
    $end = strrpos($new, "\n");
    if ($end === false) {
        return $kept;
    }
    $read += $end + 1;
    foreach (preg_grep('/^(gaz: |FAIL )/', explode("\n", substr($new, 0, $end))) as $line) {
        $kept .= $line."\n";
    }

    return $kept;
};

// The master serving now: the last one a "reloaded" line names, or the one started
$master = function (mixed $server) use ($notes): int {
    preg_match_all('/gaz: reloaded: pid (\d+)/', $notes(), $found);

    return $found[1] === [] ? proc_get_status($server)['pid'] : (int) end($found[1]);
};

// The processes of the server on a port, whoever their parent is now
$processes = function (int $port): array {
    return array_map(intval(...), array_filter(explode("\n", (string) shell_exec('pgrep -f '.escapeshellarg("tools/load/server.gaz {$port} ")))));
};

// Stops the server through the master serving now and says what is wrong with how it ended, if
// anything: a process of it left STOP_LIMIT later is killed and named
$stopServer = function (mixed $server, int $port) use ($master, $processes): ?string {
    posix_kill($master($server), SIGTERM);
    $until = microtime(true) + STOP_LIMIT;
    while (($left = $processes($port)) !== [] && microtime(true) < $until) {
        usleep(50_000);
    }
    foreach ($left as $pid) {
        posix_kill($pid, SIGKILL);
    }
    proc_close($server);

    return $left === [] ? null : count($left).' of its processes were still there '.STOP_LIMIT.'s after the stop: '.implode(' ', $left);
};

// What the master logged, each line once with how often, numbers aside
$logged = function () use ($notes): array {
    $lines = preg_grep('/^gaz: /', explode("\n", $notes()));

    return array_count_values(array_map(fn ($line) => preg_replace('/\d+/', 'N', $line), $lines));
};

// A request sent and left for its answer to be read later
$ask = function (int $port, bool $tls, string $path): mixed {
    $context = stream_context_create(['ssl' => ['verify_peer' => false, 'verify_peer_name' => false]]);
    $socket = @stream_socket_client(($tls ? 'ssl' : 'tcp')."://127.0.0.1:{$port}", $errno, $error, 5, STREAM_CLIENT_CONNECT, $context);
    if ($socket === false) {
        return null;
    }
    fwrite($socket, "GET {$path} HTTP/1.1\r\nHost: load\r\n\r\n");

    return $socket;
};

/*
 * Changes the pool while the checker runs, and returns what went wrong with the changes
 * themselves and how many workers it killed. "kill" ends a worker old enough to have accepted with
 * SIGKILL, "handlers" asks for /exit (no answer may come) and /slow (a 503 must, or over TLS the
 * close that stands for it, which is also all a worker killed meanwhile leaves), and "reload"
 * sends the master SIGUSR2 once the last reload has finished.
 */
$disturb = function (mixed $checker, mixed $server, int $port, bool $tls, array $chaos) use ($master, $ask, $notes): array {
    $problems = [];
    $kills = 0;
    $seen = [];
    $asked = [];
    $asks = 0;
    $reloads = 0;
    $reloadSent = null;
    $due = array_fill_keys($chaos, microtime(true) + 1);
    $closes = $tls || in_array('kill', $chaos, true);
    $settle = function (bool $all) use (&$asked, &$problems, $closes): void {
        foreach ($asked as $key => [$path, $socket, $at]) {
            if (! $all && microtime(true) - $at < ANSWER_LIMIT) {
                continue;
            }
            stream_set_timeout($socket, 0, 200_000);
            $answer = (string) fread($socket, 64);
            fclose($socket);
            unset($asked[$key]);
            // Asked just before the end, so the stop may have answered it instead
            if ($all && microtime(true) - $at < ANSWER_LIMIT) {
                continue;
            }
            $right = $answer === '' ? $path === '/exit' || $closes : $path === '/slow' && str_starts_with($answer, 'HTTP/1.1 503');
            if (! $right) {
                $problems[] = "{$path} was answered ".json_encode(substr($answer, 0, 40));
            }
        }
    };
    while (proc_get_status($checker)['running']) {
        usleep(50_000);
        $now = microtime(true);
        $current = $master($server);
        if ($reloadSent !== null && substr_count($notes(), 'gaz: reloaded: pid ') > $reloads) {
            $reloads++;
            $reloadSent = null;
            $due['reload'] = $now + RELOAD_EVERY;
        }
        if ($reloadSent !== null && $now - $reloadSent > RELOAD_LIMIT) {
            $problems[] = 'a reload had not finished '.RELOAD_LIMIT.'s after it was asked for';
            $reloadSent = null;
            $due['reload'] = INF;
        }
        // The master's children are its workers and, while it reloads, the new program
        preg_match_all('/starting the new program \(pid (\d+)\)/', $notes(), $programs);
        foreach (array_filter(explode("\n", (string) shell_exec("pgrep -P {$current}"))) as $pid) {
            if (! in_array($pid, $programs[1], true)) {
                $seen[$pid] ??= $now;
            }
        }
        if (in_array('kill', $chaos, true) && $now >= $due['kill']) {
            $old = array_keys(array_filter($seen, fn ($since, $pid) => $now - $since >= KILLABLE_AGE && posix_kill($pid, 0), ARRAY_FILTER_USE_BOTH));
            if ($old !== []) {
                $victim = $old[array_rand($old)];
                // Only a worker of the master serving now: one that is draining isn't started again
                if (trim((string) shell_exec("ps -o ppid= -p {$victim}")) === (string) $current && posix_kill($victim, SIGKILL)) {
                    $kills++;
                }
                unset($seen[$victim]);
            }
            $due['kill'] = $now + KILL_EVERY;
        }
        if (in_array('handlers', $chaos, true) && $now >= $due['handlers']) {
            $path = $asks++ % 2 === 0 ? '/exit' : '/slow';
            $socket = $ask($port, $tls, $path);
            if ($socket === null) {
                $problems[] = "could not connect to ask for {$path}";
            } else {
                $asked[] = [$path, $socket, $now];
            }
            $due['handlers'] = $now + HANDLER_EVERY;
        }
        if (in_array('reload', $chaos, true) && $reloadSent === null && $now >= $due['reload']) {
            posix_kill($current, SIGUSR2);
            $reloadSent = $now;
        }
        $settle(false);
    }
    // A reload under way finishes before the stop, which would otherwise go to the old master
    while ($reloadSent !== null && microtime(true) - $reloadSent < RELOAD_LIMIT && substr_count($notes(), 'gaz: reloaded: pid ') <= $reloads) {
        usleep(50_000);
    }
    $settle(true);

    return [$problems, $kills, $reloads];
};

// Holds idle connections open in the background until stopped
$hold = function (int $port, int $count, int $seconds): mixed {
    $command = ['vm/build/load/check', '-addr', "127.0.0.1:{$port}", '-hold', (string) $count, '-duration', ($seconds + 30).'s'];
    $holder = proc_open($command, [['file', '/dev/null', 'r'], ['pipe', 'w'], ['file', LOG, 'a']], $pipes);
    if (! str_starts_with((string) fgets($pipes[1]), 'holding')) {
        throw new RuntimeException("could not hold {$count} connections; see ".LOG);
    }

    return $holder;
};

// wrk's numbers: requests a second, mean and 99th percentile latency, and errors
$wrk = function (string $url, int $connections, int $seconds, bool $close): array {
    $threads = min(2, $connections);
    $command = ['wrk', '-t', (string) $threads, '-c', (string) $connections, '-d', "{$seconds}s", '--latency', ...($close ? ['-H', 'Connection: close'] : []), $url];
    $output = (string) shell_exec(implode(' ', array_map('escapeshellarg', $command)).' 2>&1');
    preg_match('/Requests\/sec:\s+([\d.]+)/', $output, $rate);
    preg_match('/Latency\s+([\d.]+\w+)/', $output, $mean);
    preg_match('/99%\s+([\d.]+\w+)/', $output, $p99);
    preg_match('/Socket errors: (.*)/', $output, $socket);
    preg_match('/Non-2xx or 3xx responses: (\d+)/', $output, $status);
    $errors = trim(($socket[1] ?? '').(isset($status[1]) ? " non-2xx {$status[1]}" : ''));

    return isset($rate[1])
        ? [sprintf('%.0f', $rate[1]), $mean[1] ?? '', $p99[1] ?? '', $errors === '' ? 'none' : $errors]
        : ['wrk failed', '', '', trim($output)];
};

// macOS keeps a closed connection's port for twice the MSL (30s by default) out of 16384, so a
// connection per request runs out of ports within a second and starves every case after it
$msl = PHP_OS_FAMILY === 'Darwin' ? (int) shell_exec('sysctl -n net.inet.tcp.msl') : 0;

$failed = false;
printf("%d workers, %ds a case\n", WORKERS, $seconds);
printf("%-40s %10s %10s %10s  %s\n", '', 'req/s', 'mean', '99%', 'errors');
foreach ($cases as $name => $case) {
    if (($case['close'] ?? false) && $msl > 1000) {
        printf("%-40s %10s  %s\n", $name, 'skipped', 'ports run out in TIME_WAIT: sudo sysctl net.inet.tcp.msl=1000');

        continue;
    }
    $tls = $case['tls'] ?? false;
    $chaos = $case['chaos'] ?? [];
    $port = $freePort();
    file_put_contents(LOG, '');
    $read = 0;
    $kept = '';
    $server = $start($port, $tls, $case['server'] ?? []);
    $holder = isset($case['hold']) ? $hold($port, $case['hold'], $seconds) : null;
    $problems = [];
    $checked = '';
    if (isset($case['check'])) {
        $command = ['vm/build/load/check', '-addr', "127.0.0.1:{$port}", '-conns', (string) $case['check'], '-duration', "{$seconds}s", ...($tls ? ['-tls'] : [])];
        $checker = proc_open($command, [['file', '/dev/null', 'r'], ['file', 'vm/build/load/check.out', 'w'], ['file', 'vm/build/load/check.out', 'a']], $pipes);
        [$problems, $kills, $reloads] = $disturb($checker, $server, $port, $tls, $chaos);
        proc_close($checker);
        $text = (string) file_get_contents('vm/build/load/check.out');
        preg_match('/\(([\d.]+) a second\)/', $text, $rate);
        preg_match('/wrong (\d+), errors (\d+); idle-close races (\d+), pipelined behind a close (\d+)/', $text, $counts);
        [, $wrong, $errors, $races, $cut] = array_map(intval(...), $counts + [0, 1, 1, 0, 0]);
        // A killed worker takes the connection it holds, and nothing else may be lost
        preg_match_all('/^FAIL .*/m', $text, $failures);
        $closed = preg_grep('/EOF|connection reset|broken pipe/', $failures[0]);
        if ($counts === [] || $wrong > 0 || $errors > $kills || count($closed) < count($failures[0])) {
            $problems[] = $counts === [] ? 'the checker gave no counts' : "wrong {$wrong}, errors {$errors}".($kills > 0 ? " with {$kills} workers killed" : '');
            array_push($problems, ...$failures[0]);
        }
        preg_match('/(\d+) dials found no local port free/', $text, $ports);
        $changes = $chaos === [] ? '' : sprintf('; %d killed, %d lost, %d reloads', $kills, $errors, $reloads);
        $checked = sprintf("%-40s %10s %10s %10s  %%s (closes the protocol allows: %d idle, %d pipelined%s)%s\n", $name, $rate[1] ?? '', '', '', $races, $cut, $changes, isset($ports[1]) ? "; {$ports[1]} dials found no local port free, which is this machine's" : '');
    } else {
        $scheme = $tls ? 'https' : 'http';
        $row = $wrk("{$scheme}://127.0.0.1:{$port}".($case['path'] ?? '/'), $case['wrk'], $seconds, $case['close'] ?? false);
        printf("%-40s %10s %10s %10s  %s\n", $name, ...$row);
    }
    if ($holder !== null) {
        proc_terminate($holder);
        proc_close($holder);
    }
    $leftover = $stopServer($server, $port);
    if ($leftover !== null) {
        $problems[] = $leftover;
    }
    $closed = substr_count($notes(), 'FAIL a held connection was closed');
    if ($closed > 0) {
        $problems[] = "{$closed} of the idle connections held were closed";
    }
    $lines = $logged();
    foreach (array_keys($lines) as $line) {
        if (preg_match(NEVER_LOGGED, $line)) {
            $problems[] = 'the master logged: '.$line;
        }
    }
    if (isset($case['check'])) {
        printf($checked, $problems === [] ? 'none' : 'FAILED');
    }
    foreach ($lines as $line => $times) {
        printf("    %6d x %s\n", $times, $line);
    }
    foreach ($problems as $problem) {
        $failed = true;
        echo "    FAIL: {$problem}\n";
    }
}
exit($failed ? 1 : 0);

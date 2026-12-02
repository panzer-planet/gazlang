<?php

// Loads tools/load/server.gaz with wrk and checks its answers with tools/load/check.go:
//   php tools/load.php [SECONDS = 10] [FILTER]
// Each case starts a server of WORKERS workers of its own, so one case's connections can't
// slow the next, and stops it after. The throughput cases are the ones docs/http.md quotes:
// keep-alive at 4, 16 and 64 connections, a connection per request, a small app's handler,
// 16 connections with 1000 idle ones in the master's table, and TLS. The check cases fail the
// run on any wrong answer or error. Numbers depend on the machine, so nothing here is a test;
// wrk and go must be on the path. On one machine the client shares the cores with the server,
// so wrk runs two threads whatever the connections: over TLS, one per four connections (16 at
// 64) took cores from the workers on six and measured 9000 a second with read errors where two
// measured 16000 with none.

chdir(dirname(__DIR__));

const WORKERS = 4;
const HELD = 1000;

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
$start = function (int $port, bool $tls): mixed {
    $command = ['bin/gaz', 'tools/load/server.gaz', (string) $port, (string) WORKERS, ...($tls ? ['tls'] : [])];
    $server = proc_open($command, [['file', '/dev/null', 'r'], ['file', '/dev/null', 'w'], ['file', 'vm/build/load/server.log', 'a']], $pipes);
    for ($tries = 0; $tries < 100; $tries++) {
        $probe = @stream_socket_client("tcp://127.0.0.1:{$port}", $errno, $error, 0.1);
        if ($probe !== false) {
            fclose($probe);

            return $server;
        }
        usleep(50_000);
    }
    throw new RuntimeException('the server did not start; see vm/build/load/server.log');
};

$stop = function (mixed $process): void {
    proc_terminate($process);
    proc_close($process);
};

// Holds idle connections open in the background until stopped
$hold = function (int $port, int $count, int $seconds): mixed {
    $command = ['vm/build/load/check', '-addr', "127.0.0.1:{$port}", '-hold', (string) $count, '-duration', ($seconds + 30).'s'];
    $holder = proc_open($command, [['file', '/dev/null', 'r'], ['pipe', 'w'], ['file', 'vm/build/load/server.log', 'a']], $pipes);
    if (! str_starts_with((string) fgets($pipes[1]), 'holding')) {
        throw new RuntimeException("could not hold {$count} connections; see vm/build/load/server.log");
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
    $port = $freePort();
    $server = $start($port, $tls);
    $holder = isset($case['hold']) ? $hold($port, $case['hold'], $seconds) : null;
    if (isset($case['check'])) {
        $command = ['vm/build/load/check', '-addr', "127.0.0.1:{$port}", '-conns', (string) $case['check'], '-duration', "{$seconds}s", ...($tls ? ['-tls'] : [])];
        $output = [];
        exec(implode(' ', array_map('escapeshellarg', $command)).' 2>&1', $output, $code);
        $text = implode("\n", $output);
        preg_match('/\(([\d.]+) a second\)/', $text, $rate);
        preg_match('/idle-close races (\d+), pipelined behind a close (\d+)/', $text, $closes);
        $verdict = $code === 0 ? 'none' : 'FAILED';
        printf("%-40s %10s %10s %10s  %s (closes the protocol allows: %s idle, %s pipelined)\n", $name, $rate[1] ?? '', '', '', $verdict, $closes[1] ?? '?', $closes[2] ?? '?');
        if ($code !== 0) {
            $failed = true;
            echo '    '.implode("\n    ", $output)."\n";
        }
    } else {
        $scheme = $tls ? 'https' : 'http';
        $row = $wrk("{$scheme}://127.0.0.1:{$port}".($case['path'] ?? '/'), $case['wrk'], $seconds, $case['close'] ?? false);
        printf("%-40s %10s %10s %10s  %s\n", $name, ...$row);
    }
    if ($holder !== null) {
        $stop($holder);
    }
    $stop($server);
}
exit($failed ? 1 : 0);

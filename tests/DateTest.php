<?php

namespace GazLang\Tests;

/**
 * lib/date.gaz's zones against zdump, the time zone database's own tool, which shares no code
 * with them. Both read the TZif files checked in under tests/fixtures/zoneinfo, so a machine's
 * own copy of the database never matters, and nor does the one PHP carries, which changes with
 * PHP: the files are the standard, and zdump says what they hold.
 *
 * Times either side of every change of offset zdump lists, and random times from 1850 to 2200
 * (past 2037, where a file's list ends and its rule takes over), must show the same date, time
 * of day, offset, daylight saving flag and abbreviation; and clock readings around each change
 * and at random must be the same times: the earlier and the later of the two a reading is
 * where the clocks went back or forward.
 */
class DateTest extends GazLangTestCase
{
    private const ZONES = [
        'Europe/London', 'Africa/Johannesburg', 'America/New_York', 'Australia/Lord_Howe',
        'Pacific/Apia', 'America/Sao_Paulo', 'Asia/Kolkata', 'UTC',
    ];

    private const FIRST = -3786825600;  // 1850-01-01

    private const LAST = 7258118400;    // 2200-01-01

    private const RANDOM = 400;

    /**
     * Seconds either side of a change that a time or a clock reading is tried at
     */
    private const AROUND = [-86400, -3601, -3600, -1800, -1, 0, 1, 1799, 1800, 3599, 3600, 7200, 86400];

    private const MONTHS = ['Jan' => 1, 'Feb' => 2, 'Mar' => 3, 'Apr' => 4, 'May' => 5, 'Jun' => 6, 'Jul' => 7, 'Aug' => 8, 'Sep' => 9, 'Oct' => 10, 'Nov' => 11, 'Dec' => 12];

    /**
     * What the clocks of a zone show, from zdump -v on its file: the offset, the daylight saving
     * flag and the abbreviation from each time on, oldest first, the first from the beginning of
     * time. zdump prints the last second before each change and the first after it, for the
     * years asked for; a line of a year that isn't four digits (the ends of time) has no time
     * read from it.
     *
     * @return list<array{int, int, int, string}> each [from, offset, dst, abbreviation]
     */
    private static function spans(string $name): array
    {
        $file = self::ROOT.'/tests/fixtures/zoneinfo/'.$name;
        exec('zdump -v -c 1849,2201 '.escapeshellarg($file), $lines);
        $spans = [];
        $last = null;
        foreach ($lines as $line) {
            if (! preg_match('/  \w{3} (\w{3}) +(\d+) (\d\d):(\d\d):(\d\d) (-?\d+) UTC? = .* (\S+) isdst=(\d) gmtoff=(-?\d+)$/', $line, $m)) {
                continue;
            }
            $state = [(int) $m[9], (int) $m[8], $m[7]];
            $time = strlen($m[6]) === 4 ? gmmktime((int) $m[3], (int) $m[4], (int) $m[5], self::MONTHS[$m[1]], (int) $m[2], (int) $m[6]) : null;
            if ($spans === [] || ($last === null && count($spans) === 1)) {
                // What held before the first change listed: the first line of all, or better the
                // first within the years asked for, a change before them being left out
                $spans = [[PHP_INT_MIN, ...$state]];
            } elseif ($time !== null && $last === $time - 1) {
                $spans[] = [$time, ...$state];
            }
            $last = $time;
        }
        if ($spans === []) {
            /*
             * No line with an offset: some zdumps print nothing, or only the ends of time as
             * times they can't show, for a zone whose clocks never change (UTC). What it shows now
             * is then what it always shows, which date says, reading the same file through the C
             * library. A zdump that isn't there leaves every zone with one span, and the counts
             * of changes at the test's end fail.
             */
            $now = (string) exec('TZ='.escapeshellarg($file)." date '+%z %Z'");
            if (! preg_match('/^([+-])(\d\d)(\d\d) (\S+)$/', $now, $m)) {
                throw new \RuntimeException("Neither zdump nor date says what {$name} shows");
            }
            $spans[] = [PHP_INT_MIN, ($m[1] === '-' ? -1 : 1) * ((int) $m[2] * 3600 + (int) $m[3] * 60), 0, $m[4]];
        }

        return $spans;
    }

    /**
     * The span a time falls in
     *
     * @param  list<array{int, int, int, string}>  $spans
     * @return array{int, int, int, string}
     */
    private static function spanAt(array $spans, int $time): array
    {
        $low = 0;
        $high = count($spans) - 1;
        while ($low < $high) {
            $middle = intdiv($low + $high + 1, 2);
            if ($spans[$middle][0] <= $time) {
                $low = $middle;
            } else {
                $high = $middle - 1;
            }
        }

        return $spans[$low];
    }

    /**
     * @param  list<array{int, int, int, string}>  $spans
     * @return array{list<int>, list<int>} times and clock readings (seconds as if in UTC) to try
     */
    private static function samples(array $spans): array
    {
        $times = [];
        $walls = [];
        foreach ($spans as $i => [$from]) {
            if ($i === 0 || $from < self::FIRST || $from > self::LAST) {
                continue; // the first is the beginning of time, not a change
            }
            $before = $spans[$i - 1][1];
            foreach (self::AROUND as $delta) {
                $times[] = $from + $delta;
                $walls[] = $from + $before + $delta;
            }
        }
        for ($n = 0; $n < self::RANDOM; $n++) {
            $times[] = mt_rand(self::FIRST, self::LAST);
            $walls[] = mt_rand(self::FIRST, self::LAST);
        }

        return [$times, $walls];
    }

    /**
     * A line per time as the zone shows it, as the program below writes them
     *
     * @param  list<array{int, int, int, string}>  $spans
     */
    private static function shown(array $spans, int $time): string
    {
        [, $offset, $dst, $abbreviation] = self::spanAt($spans, $time);

        return implode(' ', [$time, gmdate('Y-m-d H:i:s', $time + $offset), $offset, $dst, $abbreviation]);
    }

    /**
     * A line per clock reading in the zone, as the program below writes them: the earlier and the
     * later of the times it is with the offsets the zone has a day before and a day after it,
     * which are the same when only one of them fits.
     *
     * @param  list<array{int, int, int, string}>  $spans
     * @param  array<string, int>  $counts  how many readings were found once, twice and never
     */
    private static function reading(array $spans, int $wall, array &$counts): string
    {
        $offset = fn (int $time) => self::spanAt($spans, $time)[1];
        $readings = array_values(array_unique([$wall - $offset($wall - 86400), $wall - $offset($wall + 86400)]));
        sort($readings);
        $fitting = array_values(array_filter($readings, fn ($time) => $offset($time) === $wall - $time));
        $text = gmdate('Y-m-d H:i:s', $wall);
        if (count($fitting) === 1) {
            $counts['once']++;

            return "{$text} {$fitting[0]} {$fitting[0]}";
        }
        $counts[count($fitting) === 0 ? 'never' : 'twice']++;

        return "{$text} {$readings[0]} ".end($readings);
    }

    public function test_zones_agree_with_zdump_on_what_the_clocks_show_and_when()
    {
        mt_srand(20261005);
        $program = 'import "std/date.gaz";'."\n";
        $expected = [];
        $counts = ['once' => 0, 'twice' => 0, 'never' => 0];
        foreach (self::ZONES as $name) {
            $spans = self::spans($name);
            [$times, $walls] = self::samples($spans);
            $program .= '$zone = date::zone("'.$name.'", "tests/fixtures/zoneinfo");'."\n"
                .'foreach (['.implode(', ', $times).'] as $time) {
                    $m = $zone.at($time);
                    echo "{$time} " .. date::iso($m.days) .. " " .. $m.clock() .. " {$m.offset} " .. ($m.dst ? 1 : 0) .. " {$m.abbreviation}";
                }
                foreach (['.implode(', ', $walls).'] as $wall) {
                    $days = intdiv($wall - ($wall % 86400 + 86400) % 86400, 86400);
                    $reading = date::utc().at($wall);
                    $seconds = $wall - $days * 86400;
                    echo date::iso($days) .. " " .. $reading.clock() .. " " .. $zone.time($days, $seconds, date::Resolution::Earlier) .. " " .. $zone.time($days, $seconds, date::Resolution::Later);
                }'."\n";
            foreach ($times as $time) {
                $expected[] = self::shown($spans, $time);
            }
            foreach ($walls as $wall) {
                $expected[] = self::reading($spans, $wall, $counts);
            }
        }
        // Not executeCode(): the program is generated, and would be recorded for the sanitized harness
        $actual = self::succeed([], $program);
        $this->assertSameText(implode("\n", $expected)."\n", $actual, 'gaz and zdump disagree');
        // Changes of offset must be there in numbers, or this checks little
        $this->assertGreaterThan(500, $counts['twice']);
        $this->assertGreaterThan(500, $counts['never']);
    }
}

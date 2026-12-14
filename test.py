#!/usr/bin/env python3
"""Эталонные и граничные проверки. Только стандартная библиотека Python."""
from pathlib import Path
import csv
import math
import random
import struct
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parent


def run(program, *args, ok=True):
    result = subprocess.run([str(ROOT / program), *map(str, args)],
                            text=True, capture_output=True, timeout=60)
    assert (result.returncode == 0) == ok, result.stdout + result.stderr
    assert 'Начало:' in result.stdout and 'Конец:' in result.stdout
    return result


def samples(path, rate):
    with wave.open(str(path), 'rb') as wav:
        assert (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) == (1, 2, rate)
        count = wav.getnframes()
        data = wav.readframes(count)
        assert len(data) == count * 2
        return list(struct.unpack('<' + 'h' * count, data))


def synth_tests(base):
    notes, wav = base / 'notes.txt', base / 'result.wav'
    notes.write_text('69 0 10 1\n')
    for mode in (1, 3):
        result = run('synth', notes, 1760, mode, 4, wav)
        assert samples(wav, 1760) == ([0, 32767, 0, -32767] * 5)[:17]
        assert 'Максимальная амплитуда до ограничения: 32767' in result.stdout
    notes.write_text('69 0 10 1\n69 0 10 1\n')
    for mode in (1, 3):
        result = run('synth', notes, 1760, mode, 2, wav)
        assert samples(wav, 1760) == ([0, 32767, 0, -32768] * 5)[:17]
        assert 'Максимальная амплитуда до ограничения: 65534' in result.stdout
    notes.write_text('69 1 2 1\n')
    run('synth', notes, 1760, 3, 2, wav)
    assert samples(wav, 1760) == [0, 0, 32767, 0, -32767]

    rng = random.Random(11)
    for case in range(8):
        source = [(rng.randint(0, 127), rng.randint(0, 30), rng.randint(0, 30),
                   rng.choice([0, .2, .5, 1])) for _ in range(rng.randint(1, 8))]
        notes.write_text('\n'.join(' '.join(map(str, n)) for n in source))
        rate = 8000
        count = max(start + duration for _, start, duration, _ in source) * rate // 1000
        expected = [0] * count
        for midi, start, duration, volume in source:
            begin, end = start * rate // 1000, (start + duration) * rate // 1000
            frequency = 440 * 2 ** ((midi - 69) / 12)
            for i in range(begin, end):
                v = 32767 * volume * math.sin(2 * math.pi * frequency * ((i - begin) / rate))
                expected[i] += math.floor(v + .5) if v >= 0 else math.ceil(v - .5)
        expected = [min(32767, max(-32768, x)) for x in expected]
        for mode in (1, 3):
            run('synth', notes, rate, mode, case + 1, wav)
            assert samples(wav, rate) == expected

    notes.write_text('')
    run('synth', notes, 8000, 3, 2, wav)
    assert samples(wav, 8000) == [] and wav.stat().st_size == 44
    for content in ('128 0 1 1', '69 -1 1 .5', '69 0 -1 .5', '69 0 1 1.1',
                    '69 0 1 nan', '69 0 1 .5 лишнее', '69 9223372036854775807 1 .5',
                    '69 0 9223372036854775807 .5'):
        notes.write_text(content)
        run('synth', notes, 8000, 1, 1, wav, ok=False)
    notes.write_text('69 0 10 .5')
    run('synth', notes, 0, 1, 1, wav, ok=False)
    original = notes.read_bytes()
    run('synth', notes, 8000, 1, 1, notes, ok=False)
    assert notes.read_bytes() == original
    print('OK: WAV, A4, наложение, ограничение амплитуды, время нот, оба режима, ошибки')


def merge_tests(base):
    output, journal = base / 'merged.txt', base / 'reads.tsv'
    for mode in ('sync', 'async'):
        for block, limit in ((1, 1), (7, 2), (4096, 10)):
            run('merge_logs', mode, block, limit, output, journal, ROOT / 'log1.txt', ROOT / 'log2.txt')
            assert output.read_bytes() == (ROOT / 'merged_expected.txt').read_bytes()
            with journal.open() as stream:
                rows = list(csv.DictReader(stream, delimiter='\t'))
            assert [int(r['order']) for r in rows] == list(range(1, len(rows) + 1))
            assert all(r['event'] in ('READ', 'START') for r in rows)
            if mode == 'async':
                active = 0
                for row in rows:
                    active += 1 if row['event'] == 'START' else -1
                    assert 0 <= active <= limit
                assert active == 0

    rng = random.Random(3)
    files, records = [], []
    for index in range(6):
        path = base / f'log{index}.txt'
        times = sorted(rng.randint(-10, 10) for _ in range(12))
        lines = [(t, f'file{index} record{n}') for n, t in enumerate(times)]
        path.write_text('\n'.join(f'{t} {msg}' for t, msg in lines))
        files.append(path)
        records.extend((t, index, n, msg) for n, (t, msg) in enumerate(lines))
    empty = base / 'empty.txt'
    empty.write_text('')
    files.append(empty)
    expected = ''.join(f'{t} {msg}\n' for t, _, _, msg in sorted(records))
    for mode in ('sync', 'async'):
        run('merge_logs', mode, 13, 3, output, journal, *files)
        assert output.read_text() == expected
        run('merge_logs', mode, 1, 2, output, journal, empty)
        assert output.read_text() == ''

    longline = base / 'long.txt'
    longline.write_bytes(('1 ' + 'Я' * 2500 + '\r\n2 конец').encode())
    for mode in ('sync', 'async'):
        run('merge_logs', mode, 31, 2, output, journal, longline)
        assert output.read_text() == '1 ' + 'Я' * 2500 + '\n2 конец\n'

    good, bad = base / 'good.txt', base / 'bad.txt'
    good.write_text('-2 good\n10 last\n')
    for mode in ('sync', 'async'):
        for content in ('0 prefix\nwrong bad\n', '0 prefix\n9223372036854775808 bad\n',
                        '0 prefix\n-1 unordered\n', '\n'):
            bad.write_text(content)
            run('merge_logs', mode, 3, 2, output, journal, bad, good, ok=False)
            text = output.read_text()
            assert '-2 good\n' in text and '10 last\n' in text
            times = [int(row.split()[0]) for row in text.splitlines()]
            assert times == sorted(times)
            assert 'FILE_ERROR' in journal.read_text()
        run('merge_logs', mode, 5, 2, output, journal, base / 'missing.txt', good, ok=False)
        assert output.read_text() == good.read_text()
        run('merge_logs', mode, 5, 2, output, journal, good, good)
        assert output.read_text() == '-2 good\n-2 good\n10 last\n10 last\n'
    original = good.read_bytes()
    run('merge_logs', 'async', 5, 2, good, journal, good, ok=False)
    assert good.read_bytes() == original
    run('merge_logs', 'async', 0, 2, output, journal, good, ok=False)
    print('OK: слияние, одинаковые метки, лимит чтений, границы блоков, пустые/длинные файлы, ошибки')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='variant3_') as directory:
        base = Path(directory)
        synth_tests(base)
        merge_tests(base)
    print('Все проверки пройдены.')

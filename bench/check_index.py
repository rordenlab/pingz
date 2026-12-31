"""Check that indexed_gzip and rapidgzip can use the indexes written by pingz.

Usage: check_index.py <pingz>     Needs: pip install indexed_gzip rapidgzip

rapidgzip merges points that are close together, so it shows fewer.
"""
import os
import random
import subprocess
import sys
import tempfile

import indexed_gzip
import rapidgzip


def open_indexed_gzip(path, index):
    file = indexed_gzip.IndexedGzipFile(path, index_file=index)
    return file, len(list(file.seek_points()))


def open_rapidgzip(path, index):
    file = rapidgzip.open(path, parallelization=2)
    file.import_index(index)
    return file, len(file.block_offsets())


def main():
    pingz = os.path.abspath(sys.argv[1])
    random.seed(1)
    words = [random.randbytes(random.randint(2, 9)) for _ in range(5000)]
    text = b"".join(random.choices(words, k=1000000))
    cases = [(text, []), (text, ["-b", "100"]), (text, ["-R", "-b", "64"]), (text, ["-0"]),
             (text, ["-C", "comment", "-p", "1"]), (b"short", [])]
    with tempfile.TemporaryDirectory() as folder:
        name = os.path.join(folder, "data")
        for data, options in cases:
            with open(name, "wb") as file:
                file.write(data)
            subprocess.run([pingz, "-f", "--index"] + options + [name], check=True)
            for reader in open_indexed_gzip, open_rapidgzip:
                file, num_points = reader(name + ".gz", name + ".gzidx")
                offsets = [random.randrange(len(data)) for _ in range(200)]
                offsets += [max(0, block + shift) for block in range(0, len(data), 102400) for shift in (-1, 0, 1)]
                random.shuffle(offsets)
                for offset in offsets:
                    file.seek(offset)
                    if file.read(3000) != data[offset:offset + 3000]:
                        sys.exit("%s %s: wrong data at %d" % (reader.__name__, options, offset))
                print("%-18s %-22s %3d points ok" % (reader.__name__[5:], " ".join(options), num_points))
                file.close()


main()

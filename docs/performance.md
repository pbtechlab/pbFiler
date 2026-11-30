# Performance verification

pbFiler keeps directory enumeration, file watching, thumbnails, content search, line grep, file operations, and macro execution outside the UI thread on Windows and macOS. Search conditions are prepared once. Each content worker reuses its buffers and regex match state. Filename-only searches use a small pool; content search and grep use at most eight workers. Queues are bounded and results are delivered in batches. Windows search reuses native enumeration metadata instead of opening every result again.

## Measured release checks

These measurements were collected with 0.1.14. They are local SSD measurements, with filesystem caches warmed and three runs summarized by their median unless marked as a single GUI run. They describe the tested workloads, not a fixed time guarantee for network shares, cold storage, or every regular expression.

| Workload | Windows 11 x64 | macOS 26.1 arm64 |
| --- | ---: | ---: |
| Filename search, 100,000 files | 0.21 s (single run) | 0.16 s |
| Content search, 4,000 text files, about 281 MiB, 250 matches, eight-worker limit | 0.10 s | 0.18 s |
| Line grep over the same text files, eight-worker limit | 0.20 s | 0.07 s |
| Line grep over the same text files, one worker | 0.79 s | 0.21 s |
| App shows its window and queues initial scanning, 100,000-file folder | 0.30 s (single run) | 0.06 s (single run) |
| App finishes listing/sorting the 100,000-file folder | 0.67 s (single run) | 0.38 s (single run) |

The Mac directory fixture contains 100,000 files, including 96,000 empty binary files and the 4,000 text files. The Windows content fixture contains the text files; its large-directory check uses a separate 100,000-file fixture. Every sixteenth text file contains the search term at the end. The measurements include enumeration, matching and batched delivery; the GUI rows also include controller updates and sorting. Content-only results do not include UI rendering. Matching files and result counts are checked independently by the integration tests.

The Windows GUI run also restores a 500-bookmark stress configuration. In 0.1.15 the shared native folder icon is again loaded on the main thread before creating views, matching 0.1.13. This reverts the background-loading change in 0.1.14; startup time can depend on that native provider. Drive artwork remains in a background worker, and the search/grep worker pools are unchanged.

Adding threads can slow a cheap operation. In the filename benchmark, a single matching worker was faster than eight, so automatic filename search uses one matching worker alongside background enumeration. Content reads and line matching use the larger bounded pool. Warm-cache content search on the Mac fixture was dominated by enumeration, so additional workers did not improve every case.

## Reproduce on your storage

Populate the dependencies described in [build.md](build.md), then enable the optional benchmark target:

```sh
cmake -S . -B build-bench -DPBFILER_BUILD_BENCHMARKS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-bench --config Release --target pbfiler_benchmark
```

Run `pbfiler_benchmark DIRECTORY CONTENT NAME_FILTER`; for example:

```sh
./build-bench/pbfiler_benchmark /path/to/fixture "benchmark needle" "*.txt"
```

With the Visual Studio generator the executable is `build-bench/Release/pbfiler_benchmark.exe`. The tool reads the directory without modifying its files and outputs CSV with the first result-batch time, complete time, and result count for one-worker and eight-worker limits. Run multiple times to distinguish cache effects. It is excluded from release archives.

Use `--startup-trace-file /path/to/trace.log` when launching pbFiler to record process entry, language/theme loading, deferred macro VMs, window preparation, initial scan queueing, first directory batch, and completed directory listing. `--shot /path/to/capture.bmp` captures the window and exits normally; its 1.6-second capture timer is not startup time.

Content search currently has a 64 MiB per-file limit. Filename/content regex searches use PCRE2 with execution limits and cancellation. Grep supplies line/byte-column results using the documented literal/ECMAScript matching mode. Core tests also exercise a 100,000-row model, encoding boundaries, regex limits, result counts, and serialized callbacks.

## 日本語

両OSとも、一覧読み込み・変更監視・サムネイル・検索・行番号付きgrep・ファイル操作・マクロはUIスレッド外で処理します。内容検索とgrepは上限8ワーカーを使い、名前検索は列挙と少数ワーカーを組み合わせます。検索条件・バッファを再利用し、通知をまとめて画面の応答性を保ちます。

上表はSSD上でキャッシュが温まった状態の測定です。ネットワーク・初回読み込み・検索式によって時間は変わります。単体のウィンドウ表示や一覧完成と、検索エンジンだけの時間を区別しています。Macは10万ファイル、内容検索は約281MiB・4,000ファイル・250件ヒットで確認しました。ファイル名検索では並列数を増やすほうが遅かったため、適切な処理ごとに並列度を選びます。

`PBFILER_BUILD_BENCHMARKS=ON` と上記コマンドで同じエンジンを手元のストレージで測定できます。対象ファイルは変更しません。初回と複数回の測定を比較してください。起動は `--startup-trace-file` で各段階を記録できます。

上表は0.1.14での測定です。0.1.15では標準フォルダーアイコンの取得だけを0.1.13と同じ画面作成前のメインスレッドへ戻したため、起動時間はOS側の取得処理にも依存します。ドライブアイコンのバックグラウンド取得と検索・grepの並列処理は維持しています。

## File-icon presentation in 0.1.16

Directory scan workers prepare registered OS file-class icons before publishing rows. File types share a bounded cache; full per-item previews remain asynchronous. In a Windows GUI integration run with 100,000 files and one directory, the first batch had 20/20 native icons at 45 ms and the listing completed and sorted at 488 ms. The file-type cache was warmed by a previous folder, filesystem caches were in their normal state, and the controller/window were already running. These are navigation timings, not cold process-start measurements or an Explorer comparison.

A separate 100-file first-folder check had all 19 visible file icons at its first ready frame (205 ms on Windows, 92 ms on macOS). Before the change, that Windows frame contained no regular-file icons, and those 19 icons completed at 545 ms. Folder icons use their separate shared native image. Real native-provider instrumentation confirmed one file-class query per extension across files, renames, and folder changes. Rename and extension-change checks also verified image refresh without scrolling or pressing F5.

0.1.16の実コントローラー・UI検証では、Windowsの10万ファイル＋1フォルダーで、最初の20項目が45ms時点で正規アイコン付きとなり、全件読み込み・整列は488msでした。直前の別フォルダーで種類別アイコンキャッシュを温め、ファイルシステムのキャッシュは通常状態、アプリの画面は起動済みです。新規プロセスの起動時間やExplorerとの比較値ではありません。

別の100ファイルの初回フォルダー検証では、表示中の19ファイルが初回readyフレームから正規アイコン付きでした（Windows205ms、Mac92ms）。変更前のWindowsはこの時点で通常ファイルのアイコンが0件、19件が揃うまで545msでした。実OS取得回数は拡張子ごとに1回で、別フォルダーや名前変更でも共有します。フォルダー画像は別のOS画像を使います。名前・拡張子の変更後はスクロールやF5なしで画像が更新されることも確認しています。


## Folder-total responsiveness in 0.1.32

Version 0.1.32 moves the Windows default-file-manager registry check out of the
100 ms UI timer and refreshes a cached status every five seconds on a worker.
Folder totals pause immediately while viewport requests are changing, wait
1.2 seconds for foreground navigation to settle, then traverse at background
priority in bursts of at most 64 entries or 2 ms followed by a 20 ms
interruptible pause. Filesystem watcher batches are accumulated with a 512
change bound and at most one pending UI dispatch per pane.

In the final Windows regression stress run, 37,064 writes over ten seconds below a
recursively watched folder produced no timed-out UI probes; the maximum of 191
`WM_NULL` response measurements was 12.1 ms. A separate 20-second check against
the originally affected folder produced no timeout and a 9.2 ms maximum. These
figures verify responsiveness on that test machine; they are not general
filesystem throughput claims.

## Folder totals in 0.1.31

A local metadata benchmark on 2026-11-04 (Apple M5, macOS 26.1, optimized
Apple Clang build) totaled 20,000 freshly created 128-byte files in 100 folders
in **325.8 ms** using the production `DirectorySizeWorker`. The exact logical
sum was 2,560,000 bytes. Cancelling a replacement traversal returned to the
caller in **0.9 µs**. Fixture creation was excluded; this is a warm local
filesystem measurement, not a network or cold-storage claim.

One utility-priority thread serves all panes, yielding between bounded batches.
It reads metadata only, skips symlinks/reparse directories, and bounds result
queues. Normal display requests only the visible viewport after a short scroll
debounce; sorting by a folder-total column requests the filtered list. No
persistent size cache is used. Nested changes invalidate the affected UI total,
and size sorting is coalesced to at most twice per second. Cancellation and
destruction do not join a blocked filesystem call. The real-controller test
verifies totals in the normal Size column, sorting, a nested modification,
selection/filter preservation, and disabling/re-enabling the default-on setting.

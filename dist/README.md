# Windows 用のビルド済み sim

`sim-windows-x64/` フォルダは、Windows 用にビルドした `sim.exe` と、一緒に置くファイル一式です。
フォルダごと取り出して使います（リポジトリを clone するか、GitHub の「Code」→「Download ZIP」）。
`sim.exe` と `xlate` フォルダ、`native` フォルダは同じ場所に置いたままにします（C への変換方式が `xlate` の中の
ファイルを、PC 用 DLL の方式が `native` の中のファイルを使う）。
使い方はルートの `README.md` です。

| ファイル | 内容 |
| --- | --- |
| `sim.exe` | シミュレータ本体 |
| `xlate/` | C への変換方式（`exec = xlate`）が使うソース。`sim.exe` と同じビルド元のもの |
| `native/` | PC 用 DLL の方式（`exec = native`）が使うファイル。`sim.exe` と同じビルド元のもの |
| `sim_gui.html` | GUI（`sim.exe` と同じ場所に置く） |
| `sim.cfg.example` | 設定ファイルの例 |
| `native_ram_clear.c` | PC 用 DLL の方式で、マイコンの番地の範囲の RAM をクリアする関数の代わりのひな形（`native_src` に置いて書き換える） |
| `README.md` | ビルドしたときのルートの `README.md` の写し |

| 項目 | 内容 |
| --- | --- |
| ビルド元 | `sim.exe` は `659ffe0`（PR #80。`#Init...` 行の末尾の空のセル（Excel が付ける行末のカンマ）を初期化変数に数えない修正を含む）。`sim_gui.html` は `e342ece` のもののまま（入力カードの並びの整理、物理値と生の値の入力の切り替え、数値の欄の ↑↓ での増減、仕向の節を既定でたたむ変更、仕向を CSV で更新する確認と削除で信号情報からも消す変更、スライダーのカードの設定値の欄と、その欄の ↑↓ での増減） |
| ビルドした日 | `sim.exe` は 2026-12-19、`sim_gui.html` は 2026-12-17 |
| ビルド方法 | `sim.exe` は CI（GitHub Actions の `windows` ジョブ、MinGW-Builds の gcc、`build.bat` の `CC=gcc`）の成果物 `sim-windows-x64` の一番上のもの。テキストのファイルは、成果物と改行コード以外が同じであることを確かめて、リポジトリのソースの写し（LF）を置いた。`sim_gui.html` は Mac の `npm run build`（`gui/dist/sim_gui.html`）の写し |
| 依存する DLL | Windows 標準のものだけ（KERNEL32、SHELL32、WS2_32、UCRT）。MinGW の DLL は要らない |
| 確認 | 同じソースで、CI の `windows` ジョブの `tests\run_tests.bat` 931 件と、`macos` ジョブの `tests/run_tests.sh` 1190 件がすべて成功（行末にカンマを付けた `modi_excel.csv` を含む）。この `sim.exe` そのものは、手元では実行していない。以下は `sim_gui.html` を作ったときの確認。GUI の `npx vitest run` 420 件と `npx tsc --noEmit` が成功し、模擬サーバ（`npm run mock`）で、監視中の `s_tick` と同じ変数の `drv.c/s_tick` を含むテスト CSV を再生しても、信号設定・計測表・変数モニタが `s_tick` の 1 行のままであることを確かめた。`sim_gui.html` の差し替えでは、GUI の `npm test` 464 件と `npm run lint` が成功し、模擬サーバ（`npm run mock`）で、実行中の波形にマウスを置くと計測表の Hov 列に縦線と同じ時刻と値が出ること、波形が流れる間も更新されること、マウスを外すと `-` に戻ること、一時停止して再開したあとも Hov が出ること、float の値が有効 7 桁（`-18.73813`）で出ることを確かめた。入力カードの整理の差し替えでは、GUI の `npm test` 480 件と `npm run lint` が成功し、模擬サーバ（`npm run mock`）を Chrome で操作して、現在値が「現在 25.1 ℃ (651)」の形で出ること、「物理 \| 生」の切り替えで欄とスライダーの範囲が換算されて仕向ファイルに保存されること、↑↓ で欄の値だけが増減して書き込まれないこと、仕向の節が既定でたたまれることなど 25 件を確かめた。仕向の修正の差し替えでは、GUI の `npm test` 490 件と `npm run lint` が成功し、模擬サーバ（`npm run mock`）を Chrome で操作して、名前の違う CSV で選択中の仕向の初期値が CSV の並びに置き換わること、削除で一覧・仕向ファイル・信号情報ファイルから名前が消えて再読み込みでも戻らないこと、名前が重なると理由が出ることなど 9 件を確かめた。スライダーの設定値の欄の差し替えでは、GUI の `npm test` 501 件と `npm run lint` が成功し、模擬サーバ（`npm run mock`）を Chrome で操作して、停止中につまみを動かすと欄の数字が追従すること、欄に物理値を入れると生の値が反映待ちになること、範囲外の値を最大に丸めること、⚙ の枠でカードの高さが変わらないことなど 15 件を確かめた。設定値の欄の ↑↓ の差し替えでは、GUI の `npm test` 509 件と `npm run lint` が成功し、模擬サーバ（`npm run mock`）を Chrome で操作して、↑↓ で刻みぶん増減してすぐ書き込まれること、Shift で 10 倍になること、最大で止まること、刻み 0.1 で端数が出ないことなど 8 件を確かめた |

普段の配布物は CI（GitHub Actions の `windows` ジョブの成果物 `sim-windows-x64`）が作ります。
このフォルダは、CI を使えなかったときの代わりに置いたものです。ソースを変えても自動では作り直されないので、
上の「ビルド元」より新しい変更は入っていません。中のファイルは直接編集せず、作り直すときは
Windows の上で `tools\build_dist.bat` を実行します（フォルダごと置き換わる）。macOS / Linux の上で作るときは
`tools/build_windows_cross.sh`（作った `sim.exe` をその機械では実行できない）。

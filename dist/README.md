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
| ビルド元 | `sim.exe` は `9200786`（PR #82。RL78/LMF および `exec = native` の字句スコープ・列挙型対応自動ローカル変数・引数読み出し、`GET /api/locals`・スコープ対応 `POST /api/peek` を含む）。`native/sim_native_rt.c` は `bdf7243`、`sim_gui.html` は `7b8237b`（ソーストレースの変数値インライン＆ホバー表示、書換元逆引きの `SymbolSearch` 化と波形クリック双方向連動、パネルのドラッグリサイズ、左ガター圧縮、および全レビュー修正を含む） |
| ビルドした日 | 2026-12-21 |
| ビルド方法 | `sim.exe` は CI（GitHub Actions の `windows` ジョブ、MinGW-Builds の gcc、`build.bat` の `CC=gcc`）の成果物 `sim-windows-x64` の一番上のもの。テキストのファイルは、成果物と改行コード以外が同じであることを確かめて、リポジトリのソースの写し（LF）を置いた。`sim_gui.html` は Mac の `npm run build`（`gui/dist/sim_gui.html`）の写し |
| 依存する DLL | Windows 標準のものだけ（KERNEL32、SHELL32、WS2_32、UCRT）。MinGW の DLL は要らない |
| 確認 | 同じソースで、CI の `windows` ジョブおよび `macos` ジョブ（`tests/run_tests.sh` 1190 件）、GUI の `npm test` 511 件・`npm run lint` がすべて成功。この `sim.exe` そのものは手元の Windows PC では実行していない。 |

普段の配布物は CI（GitHub Actions の `windows` ジョブの成果物 `sim-windows-x64`）が作ります。
このフォルダは、CI を使えなかったときの代わりに置いたものです。ソースを変えても自動では作り直されないので、
上の「ビルド元」より新しい変更は入っていません。中のファイルは直接編集せず、作り直すときは
Windows の上で `tools\build_dist.bat` を実行します（フォルダごと置き換わる）。macOS / Linux の上で作るときは
`tools/build_windows_cross.sh`（作った `sim.exe` をその機械では実行できない）。

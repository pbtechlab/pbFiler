# pbFiler マクロ API

[English version](macro-api.md)

pbFiler は、信頼済みのローカルマクロを Lua 5.4、QuickJS-NG による JavaScript、または任意の CPython 3.11 以降で実行します。3 言語で現在呼び出せる共通オブジェクトは `App`、`Pane`、`Tab`、`FileList`、`Fs`、`UI`、`Config`、`Event` と、呼び出し引数 `args` です。

Python では同じ class を補助 namespace `pb` からも参照できます（例: `pb.Tab.active(...)`）。メソッド名は以下の言語共通 camelCase のままです。注意が必要な Python の keyword parameter は `split_from`、`destination_pane`、`destination_index`、`folders_first` と、`Config.setActiveTheme` の `theme` です。位置引数呼び出しは 3 言語間で対応を確認しやすい形です。

## マクロの配置と実行

レジストリーは次の場所を再帰走査します。

1. 同梱マクロの配置先。Windows では `pbFiler.exe` と同じ場所の `macros/`、macOS では `pbFiler.app/Contents/Resources/macros/` です。
2. ユーザーデータディレクトリの `macros/`。Windows では通常 `%LOCALAPPDATA%\pbFiler\macros`、macOS のポータブル境界では `~/Library/Application Support/pbFiler/macros` です。

大文字・小文字を区別せず、`.lua`、`.js`、`.mjs`、`.cjs`、`.py`、`.pyw` を認識します。JavaScript の拡張子は探索時の別名であり、組み込み QuickJS adapter はすべて strict global script として評価します。ESM module loader（`import`／`export`）も CommonJS の `require`／`module` も提供しません。**マクロ > マクロ** からマネージャーを開き、マクロを選んで実行します。**再スキャン**で両方の場所を更新します。有効な `@key` はマクロを直接実行します。アプリ標準のキーバインドがマクロより優先され、残る同一ショートカットを同梱マクロとユーザーマクロが宣言した場合はユーザーマクロが優先されます。一度にスケジュールできるファイル操作またはマクロは一つです。

デスクトップのマクロマネージャーからの実行は 30 秒でタイムアウトします。操作オーバーレイから実行中のマクロをキャンセルできます。完了状態は成功、キャンセル、タイムアウト、失敗として表示し、短いスカラー戻り値は成功通知にも表示します。

メニュー設定ではマクロごとにショートカット（F1〜F24を含む）と複数方向のマウスジェスチャーを設定できます。キーを記録または入力し、ジェスチャーは矢印や `up,right` のような方向列で指定します。「適用」で両方を保存、空欄で解除し、保存されたキー指定が存在しない場合は `@key` を使います。アプリ設定・ネイティブメニュー・他のマクロとの競合は警告して適用を止め、既存の割り当てを保持します。アイコン設定はブックマークと同じMaterial Icon Theme／OpenMoji選択画面と、画像・ICOファイル選択を利用できます。同梱アイコンは絶対パスではなく `material:<id>` または `openmoji:<id>` で保持します。

## ヘッダーメタデータ

メタデータはファイル先頭のコメントだけのヘッダーへ記述します。最初の空行でもコメントでもない行で解析を終え、最大 256 行または 64 KiB を読みます。未知のタグは無視し、既知タグは最初の空でない値を採用し、その後の空でない重複値または空値は診断として表示します。`@name` がなければ拡張子を除いたファイル名を使います。

| タグ | 意味 |
| --- | --- |
| `@name` | 表示名 |
| `@menu` | レジストリーが保持する論理的な分類／パス。現在のマネージャー表示はフラット一覧 |
| `@key` | アプリのキーバインドと同じ表記のショートカット |
| `@context-parent` | Windows の項目用右クリックメニューに表示する親フォルダーの絶対パス。直下の項目を選んだ場合に表示し、実行時の選択パスの一覧を `args.selection` に渡します。 |
| `@desc` | 説明 |

Lua:

```lua
-- @name 選択パス
-- @menu Tools/Examples
-- @key Ctrl+Shift+P
-- @desc 選択数を表示します。
```

JavaScript:

```javascript
// @name 選択パス
// @menu Tools/Examples
// @key Ctrl+Shift+P
// @desc 選択数を表示します。
```

Python:

```python
# @name 選択パス
# @menu Tools/Examples
# @key Ctrl+Shift+P
# @desc 選択数を表示します。
```

このほか `;` の行コメントと `/* ... */` のコメントヘッダーも受理します。解析はテキスト処理だけで、言語 VM の作成や探索は行いません。

## 呼び出しと戻り値

デスクトップのマクロマネージャーから実行すると、`args` オブジェクトには次の値が入ります。

| フィールド | 型 | 意味 |
| --- | --- | --- |
| `pane` | 整数 | フォーカス中のペイン ID（1～4） |
| `tab` | 整数または未設定 | アクティブタブ ID |
| `directory` | UTF-8 文字列または未設定 | アクティブタブのフォルダー |

下位のホストはソーステキストまたはファイルを実行できます。エントリーポイントを指定しない場合、Lua は chunk の戻り値、JavaScript は最後に評価した式、Python はグローバル変数 `result`（代入がなければ null）を返します。プログラムからホストを呼ぶ場合はドット区切りのエントリーポイントも指定できます。ソース読み込み後、その関数へ引数オブジェクト全体を渡し、関数の戻り値を結果とします。デスクトップのマクロマネージャーは現在、エントリーポイントなしでファイルを実行します。

```lua
local pane = args.pane or Pane.focused()
local tab = pane and Tab.active(pane) or nil
local paths = tab and FileList.selection(tab) or {}
UI.toast(string.format("%d 件選択", #paths))
return { count = #paths, paths = paths }
```

```javascript
const pane = args.pane ?? Pane.focused();
const tab = pane === null ? null : Tab.active(pane);
const paths = tab === null ? [] : FileList.selection(tab);
UI.toast(`${paths.length} 件選択`);
({ count: paths.length, paths });
```

```python
pane = args.get("pane") or Pane.focused()
tab = Tab.active(pane) if pane is not None else None
paths = FileList.selection(tab) if tab is not None else []
UI.toast(f"{len(paths)} 件選択")
result = {"count": len(paths), "paths": paths}
```

## Value 型とエラー

ホスト境界を通過できる値は null、真偽値、符号付き 64-bit 整数、有限の倍精度浮動小数点、UTF-8 文字列、配列、文字列キーのオブジェクトです。変換の入れ子は 64 階層までです。

- Lua は null を `nil`、配列を 1 始まりの密な table、オブジェクトを文字列キーの table に変換します。循環、疎な配列、配列キーとオブジェクトキーが混在する table は拒否します。更新系メソッドは成功時に `value, nil`（値がない場合は `true, nil`）、サービス失敗時に `nil, error` を返します。変換や実行そのもののエラーは Lua error になります。
- JavaScript は `undefined` と `null` をともに null へ変換します。`Number.MAX_SAFE_INTEGER` の範囲外の符号付き整数には `BigInt` を使い、入力 `BigInt` は符号付き 64-bit に収まる必要があります。循環、非有限数、function、symbol、1,000,000 要素を超える collection は拒否します。更新系 API の失敗は `Error` を送出します。
- Python は null を `None`、配列を list（入力では tuple も可）、オブジェクトを文字列キーの dict に変換します。整数は符号付き 64-bit に収まる必要があります。未対応オブジェクトと過度な入れ子は拒否します。更新系 API の失敗は `RuntimeError` を送出します。

オブジェクト ID とタブ ID は不透明な非負整数です。ID からパスを推定したり、次回のアプリプロセス用に保存したりしないでください。パスを含む全文字列はオブジェクトモデル境界で UTF-8 です。

## 呼び出せるオブジェクト

以下では任意引数を `?`、値がない結果を null で表します。前述の Lua の違いを除き、更新系メソッドは結果値、値がなければ `true` を返し、失敗は各言語のエラー機構で通知します。

### `App`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `App.version()` | pbFiler のバージョン文字列 |
| `App.command(command, arguments?)` | アプリコマンドを実行。`arguments.pane` で対象ペインを指定可能 |
| `App.exit()` | イベントループ終了を要求して `true` を返す |

現在のコマンド ID には `navigation.back`、`navigation.forward`、`navigation.up`、`selection.up`、`selection.down`、`selection.home`、`selection.end`、`selection.open`、`selection.all`、`bookmark.add`、`tab.new`、`tab.close` があります。file command は `file.context`、`file.copy`、`file.cut`、`file.paste`、`file.delete`、`file.new-folder`、`file.new-file`、`file.rename`、`file.bulk-rename`、`file.search`、`file.grep`、`file.properties`、`file.reveal`、`file.refresh` です。application command は `app.theme`、`app.language`、`app.settings`、`app.macros`、`app.about` です。未知の ID は失敗します。

### `Pane`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `Pane.ids()` | 表示中のペイン ID |
| `Pane.focused()` | フォーカス中のペイン ID、なければ null |
| `Pane.create(splitFrom?, split="none")` | 次のペインを作成して ID を返す。`split` は `none`、`horizontal`、`vertical` |
| `Pane.close(pane)` | ペインを閉じる。最低 1 ペインを残し、現在のデスクトップホストは最後の表示ペインだけ終了可能 |
| `Pane.focus(pane)` | ペインをフォーカスしてアクティブ化 |

現在のホストはペイン作成時に標準の 1～4 ペインレイアウトを使います。split hint は将来の任意レイアウトアダプター向けにポータブル API へ残しています。

### `Tab`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `Tab.ids(pane)` | ペイン内の順序でタブ ID を返す |
| `Tab.active(pane)` | アクティブタブ ID、なければ null |
| `Tab.open(pane, path, activate=true)` | 既存フォルダーを開き、新しいタブ ID を返す |
| `Tab.close(tab)` | タブを閉じる。最後のタブとピン留めタブは保護 |
| `Tab.activate(tab)` | タブとそのペインをアクティブ化 |
| `Tab.move(tab, destinationPane, destinationIndex)` | タブを並べ替える。現在のホストでは同一ペインだけ |
| `Tab.path(tab)` | 現在のフォルダー、なければ null |
| `Tab.navigate(tab, path)` | タブを既存フォルダーへ移動 |

`destinationIndex` は 0 始まりで、最終有効位置を超える値は末尾へ丸めます。

### `FileList`

同梱の「選択項目のフルパスをコピー」は `FileList.selection(tab)` を使います。マクロメニューから実行すると、選択したファイルとフォルダーのフルパスが Windows・macOS ともに 1 項目 1 行でクリップボードに入ります。選択が空の場合は直前のコピー内容を保持します。[Python の実装](../macros/copy_selected_full_paths.py)

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `FileList.entries(tab)` | フィルター適用後の表示項目 |
| `FileList.selection(tab)` | 選択中のパス |
| `FileList.select(tab, paths, replace=true)` | 一致する表示パスを選択し、選択数を返す |
| `FileList.sort(tab)` | `{column, direction, foldersFirst}` |
| `FileList.setSort(tab, column, direction="ascending", foldersFirst=true)` | 並び順を設定 |
| `FileList.filter(tab)` | 現在のフィルター文字列 |
| `FileList.setFilter(tab, value)` | 通常の即時フィルター文法を適用 |

列は `name`、`type`／`extension`、`size`、`modified`／`date`、方向は `ascending`／`asc` または `descending`／`desc` です。現在の表示は常にフォルダー優先のため、互換性のために `foldersFirst` を受理しますが、この動作を無効にはしません。

各項目の形は次のとおりです。

```text
{
  path: string, name: string, extension: string, directory: boolean,
  size: integer|double, modifiedUnixMs: integer, attributes: object
}
```

`attributes` は通常 `symlink`、`hidden`、`readOnly` を持ちます。grep 結果には `line`、`column`、`excerpt` も入ります。

### `Fs`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `Fs.exists(path)` | パスが存在するか |
| `Fs.stat(path)` | ファイル項目オブジェクト、なければ null |
| `Fs.copy(sources, destination, options?)` | シェルコピー。操作結果を返す |
| `Fs.move(sources, destination, options?)` | シェル移動。操作結果を返す |
| `Fs.remove(paths, options?)` | ごみ箱サービスへ移動 |
| `Fs.createDirectory(path)` | 必要な親フォルダーも作成し、パスを返す |
| `Fs.writeText(path, text, overwrite=false)` | UTF-8 バイトを書き、バイト数を返す |
| `Fs.setAttributes(path, attributes?)` | 対応するポータブル属性を変更 |

`copy`／`move` は `options.collision` の `ask`（未指定または未知値の既定）、`replace`、`keepBoth`／`keep-both`、`skip` を認識します。成功時の結果には `succeeded`、`failed`、`skipped`、`total`、`cancelled`、取得できた場合は `completedBytes` と `totalBytes` が入ります。キャンセルまたは 1 件でも失敗した場合は部分 summary を返さず、各言語の通常の action error として失敗します。skip だけでは action failure になりません。移動と削除は破壊的なため、`Fs.move` と `Fs.remove` は `options.confirmed` または `options.confirm` が厳密に `true` でなければ拒否します。`setAttributes` は現在 `{readOnly: boolean}` だけに対応します。`writeText` は `overwrite` が true でない限り既存ファイルを拒否し、親フォルダーは作りません。

Windows の copy／move／remove はネイティブ操作サービスを通り、`ask` では `IFileOperation` の競合 UI、進捗、協調的キャンセルを利用します。macOS の copy／move は `NSFileManager`、remove は `trashItemAtURL` を使い、競合方針、項目単位の進捗、項目間の協調的キャンセルに対応します。この Apple adapter には Finder の競合ダイアログがないため、`ask` で既存の移動先を検出すると、戻り値 summary の `skipped` に数えます。マクロ側で決定的に処理する場合は `replace`、`keepBoth`、`skip` を指定してください。

### `UI`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `UI.message(title, text)` | pbFiler のメッセージダイアログを表示 |
| `UI.toast(text)` | 一時通知を表示 |
| `UI.status(text)` | マクロ／操作のステータス文字列を更新 |

現在はいずれも `true` を返します。

### `Config`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `Config.get(key)` | 設定値。未知のキーは null |
| `Config.set(key, value)` | 検証後に設定を適用 |
| `Config.erase(key)` | 既知のキーを既定値へ戻す |
| `Config.save()` | atomic な設定保存を要求し、使用中の設定パスを返す |
| `Config.activeTheme()` | 選択／設定中のテーマ ID。システム連動または存在しない ID からの fallback により、現在描画中のテーマ ID と異なる場合がある |
| `Config.setActiveTheme(theme)` | システム連動を解除してテーマ ID を選択。存在しない／不正なテーマには通常の fallback 規則を適用 |

対応するキーと型は `theme: string`、`language: string`、`density: "compact"|"standard"|"relaxed"`、`renderer: "auto"|"gpu"|"software"`、`editorCommand: string`、`pythonRuntime: string`、`fontSize: number`（13～72）、`paneCount: integer`（1～4）、`followSystemTheme: boolean` です。`Config.set` は現在のメモリー上の設定を更新します。直ちに永続化するには `Config.save()` を呼んでください。設定ストアは一時ファイルと atomic replace を使います。`Config.save()` は成功時に使用中のパスを返し、書き込み失敗はスクリプト側へ通知します。renderer backend の切り替えは再起動後です。`pythonRuntime` の変更で遅延 factory を差し替えられるのは Python 初期化前だけで、初期化後は次回起動時に反映します。

### `Event`

| シグネチャ | 戻り値と動作 |
| --- | --- |
| `Event.available()` | ホストのイベントサービスが存在するか |
| `Event.Kind.AppStarted` | `"app-started"` |
| `Event.Kind.AppExiting` | `"app-exiting"` |
| `Event.Kind.FolderChanged` | `"folder-changed"` |
| `Event.Kind.SelectionChanged` | `"selection-changed"` |
| `Event.Kind.ActiveTabChanged` | `"active-tab-changed"` |

購読コールバックは言語非依存の C++ オブジェクトモデル境界にはありますが、Lua、JavaScript、Python にはまだ公開していません。このため `Event.available()` はサービスの存在を表し、言語から購読できることを表しません。

## 予約済みホストインターフェース

標準 C++ インターフェースには次のメソッドもあります。このリリースの 3 言語バインディングからは **呼び出せません**。

```cpp
ActionResult FileListObject::add_custom_column(const CustomColumn &column)
ActionResult FileListObject::set_custom_column_values(
    ObjectId tab, std::string_view column,
    const std::map<std::string, Value, std::less<>> &values_by_path)

std::optional<std::string> UIObject::input(
    std::string_view title, std::string_view prompt, std::string_view initial)
std::optional<std::size_t> UIObject::choose(
    std::string_view title, const std::vector<std::string> &items,
    std::optional<std::size_t> initial)
ObjectId UIObject::begin_progress(std::string_view title, bool cancellable)
bool UIObject::update_progress(ObjectId progress, const FsProgress &value)
void UIObject::end_progress(ObjectId progress)

ObjectId EventObject::subscribe(EventKind kind, EventCallback callback)
void EventObject::unsubscribe(ObjectId subscription)
```

`CustomColumn` は `id`、`title`、`value_type`、`preferred_width` を持ちます。`FsProgress` は完了／全項目数、完了／全 byte 数、現在の path を持ちます。`EventCallback` は `{kind, pane?, tab?, data}` を受け取ります。デスクトップホストは現在 custom column を拒否します。C++ service はマクロワーカー上で待機する `input`／`choose` ダイアログ、進捗 overlay 更新、例外を境界内に留める event 購読を実装していますが、3 言語の binding はまだこれらのメソッドを公開していません。宣言は安定した統合境界を予約するもので、この release で呼び出せるマクロ構文ではありません。

## 遅延エンジン、キャンセル、安全性

factory 登録とメタデータ走査では言語 runtime を作りません。各言語の最初のマクロを実行する直前に、そのエンジンを初期化します。

- Lua は `lua_State` を作成し、標準ライブラリーを開いてから制限とバインディングを設定します。VM 命令 1,000 回ごとにキャンセル／期限を確認します。
- QuickJS は既定 64 MiB のメモリー上限と 1 MiB のスタック上限で runtime/context を作成します。interrupt handler がキャンセル／期限を監視します。以後の呼び出しには新しい context を使います。
- Python は CPython を探索して動的ロードし、初期化または接続後に trace hook と `PyErr_SetInterrupt` を設定します。

ホストは queued、initializing、running、succeeded、cancelled、timed-out、failed 状態を記録します。例外、panic、callback、VM 確保失敗、変換エラーは C++ 境界で捕捉します。キャンセルは協調的です。CPU-bound のインタープリターコードとホストのファイル操作は監視しますが、信頼済み Python import 内の任意の blocking code が直ちに戻るとは限りません。

マクロは **信頼済みコードであり、サンドボックスではありません**。Lua は `io`、`debug`、`os.execute`、`os.exit`、`os.remove`、`os.rename`、`os.tmpname`、`package.loadlib`、C module の検索パス／loader を除去します。QuickJS は libc module を組み込まず、言語 builtin と pbFiler オブジェクトだけを公開します。Python は通常の builtin と import を残すため、`Fs` 外でもファイル、プロセス、ネットワークへアクセスできます。導入前に内容を確認してください。pbFiler の操作進捗／キャンセルを利用したい場合は `Fs.copy` または明示確認付き `Fs.move`／`Fs.remove` を使います。`writeText`、属性、フォルダー作成はホストの直接操作です。

## Python runtime の探索

Python は任意で、リンクもパッケージへの同梱もしません。最初の Python マクロを実行したときだけ探索／ロードします。

Windows の候補順:

1. `pythonRuntime` 設定。明示設定がなければ `PBFILER_PYTHON`。interpreter executable または CPython DLL を指定できます。
2. Python launcher の `py -3`。
3. PATH の `python3`、続いて `python`。
4. 現在のユーザーとローカルマシンの PEP 514 形式 Python registry entry。64-bit／32-bit view の候補を版の新しい順に試します。同じ版では、現在ユーザー 64-bit、現在ユーザー 32-bit、ローカルマシン 64-bit、ローカルマシン 32-bit の検出順を保ちます。

macOS の候補順:

1. 明示設定または `PBFILER_PYTHON`。
2. PATH の `python3`、続いて `python`。
3. `/opt/homebrew/bin/python3`、`/usr/local/bin/python3`、current Python framework、`/usr/bin/python3`。

候補は CPython 3.11 以降を識別し、ロード可能な共有ライブラリーと利用可能な隣接標準ライブラリーを提供する必要があります。探索失敗時は試行候補の診断を表示し、Lua、JavaScript、通常のファイルマネージャー利用には影響しません。

実行可能な例は [`macros/`](../macros/README.md) を参照してください。

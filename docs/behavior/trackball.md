# トラックボールの挙動

PAW3222をXIAO BLE（Peripheral）へ接続し、ボールの動きをZMKのinput splitでCornix左手（Central）へ転送します。入力処理（XY入替・AML・PAN・ジェスチャー）は左手側で行います。センサー処理の実装は`drivers/trackball/`です。

## 起動時のセンサー検出

- D7、D8、D9、D10をSCK・SDIO・CS・MOTIONへ割り当てる24通りを毎回試します。標準配線を先に試します。
- 検出結果はRAMにだけ保持し、フラッシュには書き込みません。電源を入れるたびに検出します。
- IDレジスタを複数回読み、製品IDが一致するかを確認してから使います。
- 3.3VとGNDは自動判定しません。配線ガイドに従って接続してください。

## 入力と調整値

| 設定 | 現在値 | 動作 |
| --- | ---: | --- |
| センサー解像度 | 1596 CPI | PAW3222の38 CPI刻みで、希望値1600 CPIに最も近い設定 |
| 読み取り周期 | 15 ms | センサーの移動量を定期的に読み取る |
| 出力分周 | なし | センサーの移動量をそのまま送る（デッドゾーンなし）。左手でMacのカーソル以外は1/2にする |

入力処理の向き補正・スケーリングは、センサーの取り付け方向に合わせて左Centralシールドのkeymap（`crorb_left.keymap`）で設定しています。X/Y入替・反転のあと、カーソル（Mac／Windows共通）、PAN、ジェスチャーのすべてで移動量を1/2にします（従来のXIAO側の分周と同じ）。MacとWindowsには同じカウントが届くので、速さの違いはOS側の設定（どちらもポインタ加速オフ）だけで合わせます。

## PANとGESTURE

- **PAN（レイヤー7）**：X方向を横スクロールへ変換します。軸ロックで動き始めの方向を早めに固定し、スクロール量は`zip_scroll_scaler 1 12`です。弾くと慣性スクロールが続きます（`zmk-input-processor-scroll-inertia`）。
- **GESTURE（レイヤー8）**：軸ロック後のボール方向をジェスチャーとして解釈し、カーソル移動は出しません。設定はストローク100、移動閾値6、クールダウン250 ms、eager mode有効です。
- 左右ジェスチャーは仮想デスクトップ移動、上下ジェスチャーはOSのウィンドウ概要操作を送ります。Windows系はWin+Tab、Mac系はControl+↑／↓です。左右はWindows系がWin+Control+←／→、Mac系がControl+←／→です。
- **WINDOW（レイヤー6、Space長押し）**：GESTUREと同じ設定の別ジェスチャーで、左右はウィンドウを左／右に寄せる（Win／Mac共通でWin(Cmd)+←／→）、上下はMacがCmd+↑／↓、WindowsがWin+Shift+←／→（隣のモニターへ）です。AML中でもこちらが優先されます。
- OS別のキー列は`boards/shields/crorb_left/crorb_left.keymap`で定義されています。

## 自動マウスレイヤー（AML）

- **開始**：150 ms以内に40カウント（分周前。従来の20カウントと同じ距離）以上ボールが動くとMOUSE（レイヤー9）に入ります。時間では解除しません。
- **解除**：LANG1／LANG2を送ったとき（タップ）。LANG2キーの長押し（PAN）やLANG1キーの長押し（NUM）では解除しません。Shiftだけ押して文字キーを打ったとき、FN／NUMで何か打ったときも解除します。
- **他のレイヤー**：FN／NUM／BLUETOOTH／PAN／GESTURE／WINDOW（Space長押し）を押している間はAMLを一時停止し、離すとMOUSEに戻ります。
- **MOUSEレイヤーのキー**：文字キーは単独では何も出ず、Cmd／Ctrl／Altを押している間だけ下のキーを送ります。Spaceは普通のSpaceで、長押しするとWINDOWになります。Windowsでは Win＋マウスボタン位置のキーで元のキー（Win+Lなど）を送ります。修飾キー・矢印・レイヤーキーはそのまま使えます。ノブはAML中もMAC／WINと同じ動作です（MOUSEにはノブの割当を置かない。Keymap Editorでは空欄に見える）。
- 実装：`drivers/keymap/aml_gate.c`、`mod_pass.c`、`mb_pass.c`

## 自動低電力ダウンシフト

PAW3222のSleep1／Sleep2／Sleep3自動ダウンシフトを有効にしています。これはセンサー内部の待機電力を下げる動作です。XIAO全体のDeep Sleepとは別の段階で、詳細は[電源とスリープ](power.md)を参照してください。

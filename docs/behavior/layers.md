# レイヤーの挙動

Crorbのレイヤーは`config/crorb_layout.keymap`の定義順で並びます。現在は10レイヤーです。

| ID | 名前 | 用途 |
| ---: | --- | --- |
| 0 | MAC | macOS／iOS／iPadOS用の基本配列。OS自動判定で有効になる |
| 1 | WIN | Windows／Linux系および判定前の基本配列 |
| 2 | ONISHI | 大西配列（試用）。LANG1+LANG2同時押しでオン／オフ。足りない記号は記号キーの長押し（`-`→`=`、`.`→`'`、`/`→`;`）。MAC／WINの文字キーだけを置き換え、上のレイヤーはすべてMAC／WINと同じに動く |
| 3 | NUM | LANG1の長押し中（`&lt 3 LANG1`）。左手に数字、右手の外側5列×2段に記号20個（タップでShift記号、長押しで別の記号） |
| 4 | FN | 右親指の`&mo 4`長押し中、左手3列にF1〜F12 |
| 5 | BLUETOOTH | Bluetooth接続先の選択と削除 |
| 6 | WINDOW | Spaceの長押し中、ボールの上下左右でウィンドウ移動 |
| 7 | PAN | トラックボールでスクロール |
| 8 | GESTURE | トラックボールの方向ジェスチャーでウィンドウ／デスクトップ操作 |
| 9 | MOUSE | カーソル移動とマウスボタン。自動マウスレイヤー（AML）からも使われる |

## 基本配列と自動OS判定

起動時・未接続時はWIN（ID 1）です。Bluetoothホストの読み取り情報を観察し、macOS系と判定するとMAC（ID 0）を有効にします。判定結果は接続先ごとに保存し、手動切替はありません。接続相手ごとの判定条件と限界は[OS自動判定の説明](../auto-os.md)を参照してください。

## 補助レイヤー

- FN、NUM、BLUETOOTH、PANなどはキー操作で一時的に有効にするレイヤーです。対応キーの割当はKeymap Editorで確認・変更できます。
- MOUSEはトラックボールの動きで一時的に有効になります。動作中に通常キーの大半を押しても維持し、LANG1またはLANG2で解除します。
- GESTURE（ID 8）はボールの方向をショートカットに変換します。カーソル移動は送りません。
- WINDOW（ID 6）はSpace長押し（`&lt 6 SPACE`）で有効になります。キーはすべて下のレイヤーのまま、ボールだけがウィンドウ移動になります（AML中も同じ）。
- WINのBackSpaceキーは、CtrlとAltを両方押しているときだけDeleteを送ります（Ctrl+Alt+Delete、ロック画面用）。MACは普通のBackSpaceです。片方だけならBackSpaceのままです。
- 矢印キーは普通の矢印です（↑の長押しは`'`）。
- MAC／WIN以外のレイヤーのセンサー回転入力は`&enc_off`です。MOUSEだけは割当なし（空欄）で、ノブはMAC／WINの動作になります。
- NUMのカッコキー（`()` `[]` `{}`）で入れた直後にBackSpaceを押すと、カッコを両方消します（BackSpaceの後にDeleteを送る。`drivers/keymap/pair_bs.c`）。カッコの中に何か打つ、別のキーを押す、ボールでAMLに入る（クリックする）と、BackSpaceは普通の1文字削除に戻ります。

Keymap Editorでレイヤーの順番を変えるとLED色・OS判定の参照番号も関係します。特にMAC=0、WIN=1、ONISHI=2、NUM=3、FN=4、BLUETOOTH=5、WINDOW=6、PAN=7、GESTURE=8、MOUSE=9は、関連コードと一緒に確認してください。

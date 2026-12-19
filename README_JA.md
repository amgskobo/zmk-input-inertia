# ZMK Inertia Input Processor

[![Test](https://github.com/amgskobo/zmk-input-inertia/actions/workflows/test.yml/badge.svg)](https://github.com/amgskobo/zmk-input-inertia/actions/workflows/test.yml)

[English](README.md)

このモジュールは、ZMKの**入力処理パイプライン**に**マウスの慣性（Inertia）効果を追加します。トラックパッドやトラックボールなどの相対移動入力が終了した後、設定された減衰率に従って動きを継続**させ、自然な慣性スクロールやマウス移動を実現します。

相対座標イベント (`INPUT_EV_REL`) のみを利用して動作するため、標準的なトラックパッドやトラックボールであれば機種を問わず利用可能です。

---

## ✨ 機能概要

* **慣性移動/スクロール:** 入力イベント（マウス移動またはスクロール）が停止した後、動きを徐々に減衰させながら継続します。
* **Q8固定小数点演算:** 浮動小数点演算を用いない軽量な実装により、MCUへの負荷を最小限に抑えつつ、滑らかな減衰挙動を実現しています。
* **個別設定:** マウス移動とスクロールで独立したパラメータ（減衰率、更新間隔、しきい値）を持っています。

---

## 🛠️ インストールと設定

### 1. モジュールの組み込み

プロジェクトの `config/west.yml` ファイルに以下を追加します。

```yaml
manifest:
  remotes:
    - name: amgskobo
      url-base: https://github.com/amgskobo
  projects:
    - name: zmk-input-inertia
      remote: amgskobo
      revision: main
```

### 2. DTSインクルード

キーボードのDTSファイル（例: `boards/arm/my_keyboard/my_keyboard.dts`）に以下の行を追加します。

```dts
#include <zmk-input-inertia/input/processor/input_inertia.dtsi>
```

### 3. DTSインスタンス設定

必要に応じて、慣性プロセッサの設定を調整します。

```dts
#include <zephyr/dt-bindings/input/input-event-codes.h>

&zip_inertia {
    trigger-ms = <35>;                 // 以下4項目のデフォルト値（ms）
    move-trigger-ms = <20>;            // タッチイベントがない場合: カーソル移動後の慣性開始までの待ち時間（ms）
    scroll-trigger-ms = <35>;          // タッチイベントがない場合: スクロール後の慣性開始までの待ち時間（ms）
    move-release-ms = <20>;            // タッチイベントがある場合: 最後のカーソル移動から指を離すまでの猶予（ms）
    scroll-release-ms = <50>;          // タッチイベントがある場合: 最後のスクロールからすべての指を離すまでの猶予（ms）

    // --- マウス移動の設定 ---
    move-decay-factor-int = <90>;       // 更新ごとに保持する速度 (0-99%)
    move-report-interval-ms = <35>;     // レポート送信間隔 (ms)
    move-threshold-start = <15>;        // 慣性が発動する最小移動量 (pix/report)
    move-threshold-stop = <1>;          // 慣性が停止する移動量 (pix/report)

    // --- スクロールの設定 ---
    scroll-decay-factor-int = <85>;    // スクロール減衰率
    scroll-report-interval-ms = <65>;  // スクロールレポート間隔 (ms)
    scroll-threshold-start = <2>;      // 慣性が発動する最小スクロール量 (pix/report)
    scroll-threshold-stop = <0>;       // 慣性が停止するスクロール量 (pix/report)

    // --- タッチと慣性停止の設定 ---
    touch-codes = <INPUT_BTN_TOUCH>; // タッチとして扱うイベントコード
    cancel-codes = <INPUT_BTN_TOUCH INPUT_BTN_0 INPUT_BTN_1 INPUT_BTN_2>; // 慣性を停止するイベントコード

    // 任意: Ctrl 押下中はスクロール慣性を停止/抑止する
    cancel-modifiers = <(MOD_LCTL | MOD_RCTL)>;
};
```

### 4. パイプラインへの追加

`zmk,input-listener` の `input-processors` リストの**最後**に追加してください。

この慣性プロセッサは、慣性発動中に生成されるイベントを次のインプットプロセッサに渡さず、直接HIDエンドポイントへ送信します。そのため、移動量のスケーリングやスクロールへの変換などの処理がすべて完了した「最終的な入力値」を受け取れるように、必ず入力プロセッサパイプラインの**最後**に配置してください。

```dts
&trackball_listener {
    // 1. 通常のマウス移動 (デフォルト)
    input-processors = <&zip_xy_scaler 1 1>,
                       <&zip_inertia>; // ★同一ノードを参照

    // 2. スクロールモード (例: レイヤー1有効時)
    scroll {
        layers = <1>;
        input-processors = <&zip_xy_to_scroll_mapper>, // 移動をスクロールに変換
                           <&zip_inertia>; // ★同一ノードを参照 (重要: 同じノードを指定)
    };
};
```

> [!IMPORTANT]
> **スクロール・マウス移動との共有**
> 慣性スクロール中にマウスカーソルを動かした際（またはその逆）、即座に慣性を停止させるために、**スクロールとマウス移動は同一のデバイスツリーノード（&zip_inertia）を参照する必要があります。** これにより、異なる操作が行われたことを検知し、自然な停止処理が行われます。

### 5. タッチイベントへの対応

`INPUT_BTN_TOUCH`に対応しているデバイスでは、指を離すとタイムアウトを待たずに慣性が始まり、同じパッドにもう一度触れると止まります。
`touch-codes`でタッチとして扱うコードのリストを、`cancel-codes`で慣性を止める操作に対応する`INPUT_EV_KEY`のコードのリストを指定できます。
最後のカーソル移動から指を離すまでの猶予は`move-release-ms`、最後のスクロールからすべての指を離すまでの猶予は`scroll-release-ms`で指定します。猶予時間以上経ってから指を離すと、慣性は始まりません。

---

## 🚀 最適化ガイド

### タッチイベントがない場合の「2倍の法則」

スムーズな操作感のために、`trigger-ms`（個別に設定する場合は `move-trigger-ms` と `scroll-trigger-ms`）の設定が非常に重要です。

* **課題:** ZMKはX軸とY軸の移動を個別のイベントとして処理します。処理の揺らぎ（ジッター）により、次のパケットが数ms遅れることがあります。
* **解決策:** 待ち時間をセンサーのポーリング間隔の**2倍以上**に設定してください。
  * 例: 15ms周期で報告するセンサーの場合、**30ms** または **35ms** を推奨します。
* **理由:** センサーのレポート間隔のばらつきや処理タイミングの微細なズレにより、操作継続中にも関わらず「停止」と誤判定されるのを防ぐためです。この猶予を持たせることで、操作中の意図しない慣性発動（カーソルの暴れやカクつき）を確実に回避します。

### スクロール時の猶予を調整する (scroll-release-ms)

2本指でスクロールすると、片方の指が少し遅れて離れることがあります。そのため、1本指でカーソルを動かすときよりも、操作を終えてからすべての指が離れるまでに時間がかかる場合があります。
この場合は、`scroll-release-ms`を大きくすると、スクロール時に指を離すまでの猶予だけを延ばせます。
指を止めてから離してもスクロールが続く場合は、`scroll-release-ms`を短くしてください。

---

## 📖 技術的な詳細

慣性処理において、速度が「1」を下回った際に情報を切り捨ててしまうと、動きが不自然に途切れてしまいます。
本モジュールでは、Q8固定小数点演算を使い、更新間で1カウント未満の動きを保持します。

1. **理想速度の構築 (Expansion):**
    入力速度をQ8形式（256倍）に拡張し、前回の計算で生じた「余剰（Remainder）」を加算します。
    `理想速度(Q8) = 入力速度 * 256 + 余剰`
2. **減衰の適用 (Decay):**
    この「理想速度」全体に対して減衰率を乗算します。これにより、整数部だけでなく余剰部分も含めて正確に減衰されます。
3. **出力値の決定 (Rounding):**
    減衰後の値を最も近い整数へ丸め、ちょうど中間の場合はゼロから遠い側を選びます。正方向と負方向で対称な軌跡になります。
4. **余剰の更新 (Update Remainder):**
    `減衰後の値(Q8) - 出力値(Q8)` を次回の余剰として保存します。Q8の量子化誤差を更新ごとに捨てず、次の計算へ持ち越します。

### ⚡ なぜ高速なのか？

ZMKが動作する多くの組み込みMCUは、浮動小数点演算（float/double）をハードウェアで処理する機能が限定的です。
ホットパスは32-bit整数演算だけで処理します。百分率からQ8への変換はビルド時に解決され、workの予約も軸ごとではなく、完成した入力フレームごとに1回だけ行います。

## Configuration Reference

| プロパティ | 型 | 既定値 | 説明 |
| :--- | :--- | :--- | :--- |
| `trigger-ms` | int | 35 | 下記4項目のうち、省略した項目に適用する共通値。範囲は1〜65535 ms。 |
| `move-trigger-ms` | int | `trigger-ms` | タッチイベントがない場合のカーソル移動後の慣性開始待ち時間（1〜65535 ms）。 |
| `scroll-trigger-ms` | int | `trigger-ms` | タッチイベントがない場合のスクロール後の慣性開始待ち時間（1〜65535 ms）。 |
| `move-release-ms` | int | `trigger-ms` | タッチイベントがある場合の最後のカーソル移動から指を離すまでの猶予（1〜65535 ms）。 |
| `scroll-release-ms` | int | `trigger-ms` | タッチイベントがある場合の最後のスクロールからすべての指を離すまでの猶予（1〜65535 ms）。 |
| `move-decay-factor-int` | int | 90 | レポート間隔ごとに保持する速度。範囲は0〜99%。大きいほど滑ります。 |
| `move-report-interval-ms` | int | 35 | 慣性移動レポートの間隔。範囲は1〜65535 ms。 |
| `move-threshold-start` | int | 15 | 慣性開始に必要な直前の手動フレームの絶対差分。範囲は1〜32767。 |
| `move-threshold-stop` | int | 1 | 両軸がこの値以下になると停止。範囲は0以上かつ`move-threshold-start`未満。 |
| `scroll-decay-factor-int` | int | 85 | スクロールで保持する速度。範囲は0〜99%。 |
| `scroll-report-interval-ms` | int | 65 | スクロール慣性の更新間隔。範囲は1〜65535 ms。 |
| `scroll-threshold-start` | int | 2 | スクロール慣性開始に必要な絶対差分。範囲は1〜32767。 |
| `scroll-threshold-stop` | int | 0 | 両軸がこの値以下になると停止。範囲は0以上かつ`scroll-threshold-start`未満。 |
| `touch-codes` | array | `<INPUT_BTN_TOUCH>` | タッチとして扱う`INPUT_EV_KEY`のコード（最大32個）。 |
| `cancel-codes` | array | `<INPUT_BTN_TOUCH>` | 指定したコードの`INPUT_EV_KEY`イベントで値が0以外なら、同じリスナーのカーソルとスクロールの慣性が止まります。 |
| `cancel-modifiers` | int | 0 | 指定した修飾キーのいずれかを押している間、スクロール慣性を停止し、新たな慣性も抑止します。左右のShiftを指定する例：`(MOD_LSFT \| MOD_RSFT)`。 |
| `cancel-scroll-inertia-on-ctrl` | bool | false | **非推奨。** `cancel-modifiers`に左右のCtrlを追加し、どちらかを押している間はスクロール慣性を停止・抑止します。互換性のために残しています。代わりに `cancel-modifiers = <(MOD_LCTL \| MOD_RCTL)>;` を使ってください。 |

### decay factor の範囲

decay factorは百分率で、ビルド時に範囲検査されます。

| 値 | 挙動 |
| :--- | :--- |
| `0` | trigger発火時に慣性レポートを送らず停止します |
| `1`〜`99` | 速度が減衰し、小さいほど速く止まります |
| `100`以上 | 慣性が収束しないため、ビルド時に拒否されます |

不正な更新間隔、しきい値の範囲、開始・停止しきい値の順序もビルド時に拒否されます。

## 並行処理と複数listener

X/Yイベントは`sync`が付いたイベントで入力フレームが閉じるまで蓄積されます。deviceが送らなかった軸は、そのフレームでは0として扱います。ZMK input listenerごとにフレームと速度履歴を分離するため、2つのdeviceの軸が誤って混ざることはありません。ビルドで定義されたlistenerの範囲外のindexを持つイベントは専用の履歴を持たず、先頭listenerの履歴に混ざらないよう、変更せずにそのまま通過させます。

手動のpointer／scroll入力は、listenerをまたいで競合する予約中・実行中の慣性を停止します。停止時にはatomic generation counterを更新します。遅延callbackはreport送信前にgenerationを再確認し、処理中に手動入力が状態を変更していた場合は古い出力を捨てます。

減衰callbackとそこからのHID reportは、Zephyrのsystem work queueではなく、
ZMKの共有low-priority work queueで実行します。慣性が連続している間も、Bluetooth、
split、watchdogなどのsystem workを遅延させません。

## テスト

依存のない算術・フレームテスト:

```sh
bash ./tests/run-docker.sh
```

upstream ZMKビルドとdevicetree guardテスト:

```sh
bash ./tests/run-integration-docker.sh
```

coreテストは最適化、ASan/UBSan、32-bitの3構成で実行します。統合テストは最新upstream ZMKに対してビルドし、危険なdevicetree値が想定した理由で失敗することを確認します。

## ライセンス

このプロジェクトは[MIT License](./LICENSE)で公開されています。

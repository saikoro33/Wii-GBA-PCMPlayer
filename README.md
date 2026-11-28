# Wii-GBA PCM Player

WiiからJoyBus通信を利用して、ゲームボーイアドバンス（GBA）でPCM音声をストリーミング再生するプロジェクト

## 機能

- Wii側での再生音声の選択・制御
- GBAでの8192Hz・8bit・モノラルPCM再生
- ダブルバッファによるストリーミング再生

## 開発環境

- devkitPro
- devkitPPC / libogc（Wii）
- devkitARM / libgba（GBA）

## ビルド方法

```
cd gba_pcm_player_mb
make
```
※GBA側は"_mb"で終端しないとマルチブート向けのビルドにならないので注意

```
cd wii
make
```

## PCM音声の作成

FFmpegを使用して音声ファイルを8192Hz・8bit・モノラルのRAW PCM形式に変換する
（以下mp4からの変換例）
```sh
ffmpeg -i input.mp4 -vn -af "volume=1.0" -ar 8192 -ac 1 -c:a pcm_s8 -f s8 output.pcm
```
※volumeを調整しないとGBAでの音量が小さいことがある。

## 使用方法

### 1. SDカードへの配置

WiiのSDカードに以下のファイルを配置する。

```text
sd:/
├── sounds/
│   └── *.pcm
├── gba/
│   └── pcm_player_mb.gba
└── apps/
    └── Wii-GBA-PCMPlayer/
        └── boot.dol
```

### 2. GBAの起動

GBAをマルチブートで起動する。
その後、WiiのHomebrew Channel（HBC）から[gba-link-cable-rom-sender v1.2](https://github.com/FIX94/gba-link-cable-rom-sender) を使用して、
`pcm_player_mb.gba` をGBAへマルチブート送信する。
成功すると以下の様にGBA画面にメッセージが表示されます。
![GBA PCM Player](gba-img.png)

### 3. Wii側の起動

HBCから `Wii-GBA-PCMPlayer` を起動する。
Wii側でPCMファイルを選択すると、JoyBus経由でGBAへ音声データが転送されてPCM音声がストリーミング再生される。

## デモ動画

[使用方法・動作デモ（MP4）](how_to_use.mp4)

動作確認用のサンプルPCMファイルは [sounds/](sounds/) に収録しています。
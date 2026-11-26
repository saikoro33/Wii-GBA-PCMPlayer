# Wii-GBA PCM Player

WiiからJoyBus通信を使用して、ゲームボーイアドバンス（GBA）へPCM音声をストリーミング再生するプロジェクトです。

## 機能

- 8192Hz・8bit・モノラルPCM再生
- ダブルバッファによる連続再生
- DMAを使用した音声出力

## 開発環境

- devkitPro
- devkitPPC / libogc（Wii）
- devkitARM / libgba（GBA）

## ビルド方法

```sh
make -C gba
make -C wii
```

## ディレクトリ構成

```text
gba/
├── Makefile
└── source/
    └── pcm_player_mb.c

wii/
├── Makefile
└── source/
    ├── pcm-player.c
    └── template.c
```
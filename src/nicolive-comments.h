#pragma once

#include <string>

class QWidget;

// コメントのドック（ニコ生・Twitch のコメント表示と VOICEVOX 読み上げ）を作る
QWidget* CreateNicoliveCommentDock();

// 接続する番組を切り替える（UI スレッドから呼ぶ）。programId が空なら切断
void NicoliveCommentsSetProgram(const std::string& programId, const std::string& viewUri,
                                const std::string& session);

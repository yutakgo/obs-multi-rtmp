#pragma once

#include <string>

class QWidget;

// コメントのドック（ニコ生・Twitch のコメント表示と VOICEVOX 読み上げ）を作る
QWidget* CreateNicoliveCommentDock();

// 接続する番組を切り替える（UI スレッドから呼ぶ）。programId が空なら切断
// 配信トラブルなどのお知らせをコメント欄に出し、設定が ON なら声でも知らせる（UI スレッドから呼ぶ）
void NicoliveAlert(const std::string& text);

void NicoliveCommentsSetProgram(const std::string& programId, const std::string& viewUri,
                                const std::string& session);

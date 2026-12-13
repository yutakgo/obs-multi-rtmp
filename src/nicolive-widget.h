#pragma once

#include <functional>
#include <list>

class QWidget;
class PushWidget;

// ニコ生パネル（自動延長・番組の開始/終了・同時配信との連動）を作る
// getTargets は同時配信の配信先一覧を返す（ニコ生の配信先を探すのに使う）
QWidget* CreateNicoliveWidget(QWidget* parent, std::function<std::list<PushWidget*>()> getTargets);

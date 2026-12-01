#pragma once
#include <QDialog>
#include <QGuiApplication>
#include <QLayout>
#include <QScreen>
#include <QScrollArea>
#include <QSizePolicy>
#include <QTabWidget>
#include <QTabBar>
#include <QTimer>

namespace ResponsiveDialog {
inline QScrollArea* ScrollContent(QWidget* content, QWidget* parent) {
    auto* scroll = new QScrollArea(parent);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    if (auto* l = content->layout()) {
        l->setSizeConstraint(QLayout::SetMinimumSize);
    }
    scroll->setWidget(content);
    return scroll;
}
inline void ScrollTabs(QTabWidget* tabs) {
    const int selected = tabs->currentIndex();
    const int count = tabs->count();
    for (int i = 0; i < count; ++i) {
        auto* page = tabs->widget(i);
        const auto text = tabs->tabText(i);
        const auto icon = tabs->tabIcon(i);
        const auto tip = tabs->tabToolTip(i);
        const bool enabled = tabs->isTabEnabled(i);
        tabs->removeTab(i);
        auto* scroll = ScrollContent(page, tabs);
        tabs->insertTab(i, scroll, icon, text);
        tabs->setTabToolTip(i, tip);
        tabs->setTabEnabled(i, enabled);
    }
    tabs->setCurrentIndex(selected);
    tabs->setUsesScrollButtons(true);
}
inline void FitToScreen(QDialog* dialog) {
    if (auto* l = dialog->layout()) l->activate();
    auto* screen = dialog->parentWidget() ? dialog->parentWidget()->screen() : dialog->screen();
    if (!screen) screen = QGuiApplication::primaryScreen();
    if (!screen) return;
    const auto bounds = screen->availableGeometry().adjusted(12, 32, -12, -20);
    const auto size = dialog->size().expandedTo(dialog->minimumSizeHint()).boundedTo(bounds.size());
    dialog->resize(size);
    const auto pos = dialog->pos();
    dialog->move(qBound(bounds.left(), pos.x(), qMax(bounds.left(), bounds.right() - dialog->width() + 1)),
                 qBound(bounds.top(), pos.y(), qMax(bounds.top(), bounds.bottom() - dialog->height() + 1)));
}
} // namespace ResponsiveDialog

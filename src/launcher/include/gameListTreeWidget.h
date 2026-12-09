#ifndef GAME_LIST_TREE_WIDGET_H
#define GAME_LIST_TREE_WIDGET_H

#include <QByteArray>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPixmap>
#include <QPoint>
#include <QResizeEvent>
#include <QString>
#include <QTreeWidget>
#include <QListView>

// Both views use the same decoded artwork; the view owns only scaled pixmaps.
template <class View>
class GameArtworkView: public View {
public:
	explicit GameArtworkView(QWidget* parent = nullptr): View(parent) {
		this->setAutoFillBackground(false);
		this->viewport()->setAutoFillBackground(false);
	}

	void SetBackgroundImage(const QString& key, const QPixmap& source) {
		if (m_path == key && m_source.cacheKey() == source.cacheKey()) {
			return;
		}
		m_path = key;
		m_source = source;
		UpdateScaledBackground();
		this->viewport()->update();
	}

protected:
	void resizeEvent(QResizeEvent* event) override {
		View::resizeEvent(event);
		UpdateScaledBackground();
	}

	void paintEvent(QPaintEvent* event) override {
		{
			QPainter painter(this->viewport());
			painter.setClipRegion(event->region());
			painter.fillRect(event->rect(), this->palette().brush(QPalette::Base));
			if (!m_scaled.isNull()) {
				painter.drawPixmap(m_scaled_pos, m_scaled);
				auto overlay = this->palette().color(QPalette::Base);
				overlay.setAlpha(145);
				painter.fillRect(event->rect(), overlay);
			}
		}
		View::paintEvent(event);
	}

private:
	void UpdateScaledBackground() {
		m_scaled = QPixmap();
		const auto size = this->viewport()->size();
		if (m_source.isNull() || size.isEmpty()) {
			return;
		}
		m_scaled = m_source.scaled(size, Qt::KeepAspectRatioByExpanding,
		                           Qt::SmoothTransformation);
		m_scaled_pos = QPoint((size.width() - m_scaled.width()) / 2,
		                      (size.height() - m_scaled.height()) / 2);
	}

	QString m_path;
	QPixmap m_source;
	QPixmap m_scaled;
	QPoint m_scaled_pos;
};

class GameListTreeWidget: public GameArtworkView<QTreeWidget> {
public:
	using GameArtworkView<QTreeWidget>::GameArtworkView;
};

class GameGridView: public GameArtworkView<QListView> {
public:
	using GameArtworkView<QListView>::GameArtworkView;
};

#endif // GAME_LIST_TREE_WIDGET_H

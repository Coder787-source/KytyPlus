#include "configurationListWidget.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QListView>
#include <QSettings>
#include <QSlider>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTreeWidget>
#include <cstdio>
#include <cstdlib>

static void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "LauncherGameViewTests: %s\n", message);
		std::abort();
	}
}

int main(int argc, char** argv) {
	QApplication app(argc, argv);
	QTemporaryDir temp;
	Check(temp.isValid(), "temporary launcher fixture");
	const auto previous = QDir::currentPath();
	Check(QDir::setCurrent(temp.path()), "isolate launcher settings");
	QDir root(temp.path());
	Check(root.mkpath(QStringLiteral("games/fixture/sce_sys")), "create game metadata directory");
	QFile eboot(root.filePath(QStringLiteral("games/fixture/eboot.bin")));
	Check(eboot.open(QIODevice::WriteOnly), "create scanner fixture");
	eboot.close();
	QImage image(512, 512, QImage::Format_RGB32);
	image.fill(Qt::blue);
	Check(image.save(root.filePath(QStringLiteral("games/fixture/sce_sys/icon0.png"))),
	      "write full-resolution square artwork");
	{
		QSettings settings(QStringLiteral("Kyty.ini"), QSettings::IniFormat);
		settings.setValue(QStringLiteral("Launcher/game_dirs"), QStringList {root.filePath(QStringLiteral("games"))});
		settings.setValue(QStringLiteral("Launcher/grid_icon_width"), 224);
		settings.sync();
	}
	{
		ConfigurationListWidget widget;
		auto* slider = widget.findChild<QSlider*>(QStringLiteral("grid_size_slider"));
		auto* list = widget.findChild<QTreeWidget*>(QStringLiteral("cfgs_list"));
		auto* grid = widget.findChild<QListView*>(QStringLiteral("cfgs_grid"));
		auto* toggle = widget.findChild<QToolButton*>(QStringLiteral("grid_view_button"));
		Check(slider && list && grid && toggle, "game view controls exist");
		Check(list->topLevelItemCount() == 1 && grid->model()->rowCount() == 1,
		      "both views contain the same scanned game");
		Check(list->iconSize() == QSize(112, 112), "saved icon width produces larger list icons");
		Check(slider->maximum() == 512, "slider exposes the larger maximum");
		slider->setValue(slider->minimum());
		const auto small = list->iconSize();
		slider->setValue(slider->maximum());
		Check(list->iconSize() == QSize(256, 256) && list->iconSize().width() > small.width(),
		      "slider resizes list icons through the full range");
		Check(list->topLevelItem(0)->sizeHint(0).height() >= 268,
		      "list rows grow with the icons");
		toggle->setChecked(true);
		Check(grid->iconSize() == QSize(512, 512), "grid uses square full-size icon boxes");
		Check(grid->gridSize().width() > 512 && grid->gridSize().height() > 512,
		      "grid cells reserve room for artwork and text");
		widget.WriteSettings();
	}
	{
		ConfigurationListWidget restored;
		Check(restored.findChild<QSlider*>(QStringLiteral("grid_size_slider"))->value() == 512,
		      "large icon setting survives reopening");
		Check(restored.findChild<QToolButton*>(QStringLiteral("grid_view_button"))->isChecked(),
		      "grid selection survives reopening");
	}
	Check(QDir::setCurrent(previous), "restore working directory");
	std::puts("Launcher game view regression tests passed");
	return 0;
}

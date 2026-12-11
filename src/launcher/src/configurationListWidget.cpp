#include "configurationListWidget.h"

#include "common/common.h"
#include "additionalContentDialog.h"
#include "cheatFile.h"
#include "common/archive.h"
#include "compatibilityDatabase.h"
#include "configuration.h"
#include "configurationEditDialog.h"
#include "configurationItem.h"
#include "gameListTreeWidget.h"
#include "gameContent.h"
#include "inputMappingDialog.h"
#include "logViewerDialog.h"
#include "mainDialog.h"
#include "patchesDialog.h"
#include "trophyViewerDialog.h"

#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAction>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QCursor>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QListView>
#include <QSortFilterProxyModel>
#include <QSlider>
#include <QShortcut>
#include <QHBoxLayout>
#include <QImageReader>
#include <QBuffer>
#include <algorithm>
#include <QIcon>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QStyle>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QtCore>

#include <memory>

#include "ui_configuration_list_widget.h"

constexpr char CONF_FILE_NAME[]    = "Kyty.ini";
constexpr char CONF_ORG_NAME[]     = "Kyty";
constexpr char CONF_APP_NAME[]     = "Kyty";
constexpr char CONF_SECTION_NAME[] = "GameConfigurations";
constexpr char CONF_LAUNCHER[]     = "Launcher";
constexpr char CONF_GAME_DIR[]     = "game_dir";
constexpr char CONF_GAME_DIRS[]    = "game_dirs";
constexpr char CONF_ADDONS_DIR[]   = "addons_dir";
constexpr char CONF_GLOBAL[]       = "GlobalConfiguration";
constexpr char SAVE_DATA_DIR[]     = "_SaveData";

constexpr int GAME_NAME_COLUMN             = 0;
constexpr int GAME_SERIAL_COLUMN           = 1;
constexpr int GAME_VERSION_COLUMN          = 2;
constexpr int GAME_FIRMWARE_VERSION_COLUMN = 3;
constexpr int GAME_SIZE_COLUMN             = 4;
constexpr int GAME_PATH_COLUMN             = 5;
constexpr int GAME_STATUS_COLUMN           = 6;
constexpr int GAME_COMMENT_COLUMN          = 7;

static QString NormalizeGameDirectory(const QString& dir) {
	const auto trimmed = dir.trimmed();
	if (trimmed.isEmpty()) {
		return {};
	}

	return QDir::cleanPath(QDir(trimmed).absolutePath());
}

static QString PathKey(const QString& path) {
	auto normalized = NormalizeGameDirectory(path);
	if (normalized.isEmpty()) {
		normalized = QDir::cleanPath(path.trimmed());
	}
	if (normalized.isEmpty()) {
		return {};
	}

	auto canonical = QFileInfo(normalized).canonicalFilePath();
	if (canonical.isEmpty()) {
		canonical = normalized;
	}
	canonical = QDir::cleanPath(canonical);

#ifdef __linux__
	return canonical;
#else
	return canonical.toCaseFolded();
#endif
}

static QStringList NormalizeGameDirectories(const QStringList& dirs) {
	QStringList   dirs_ret;
	QSet<QString> seen;

	for (const auto& dir: dirs) {
		const auto normalized = NormalizeGameDirectory(dir);
		const auto key        = PathKey(normalized);
		if (normalized.isEmpty() || key.isEmpty() || seen.contains(key)) {
			continue;
		}

		seen.insert(key);
		dirs_ret.append(normalized);
	}

	return dirs_ret;
}

static QStringList SettingsStringList(const QVariant& value) {
	auto list = value.toStringList();
	if (!list.isEmpty()) {
		return list;
	}

	const auto text = value.toString();
	return text.isEmpty() ? QStringList() : QStringList({text});
}

namespace {

class GameGridModel final: public QSortFilterProxyModel {
public:
	using QSortFilterProxyModel::QSortFilterProxyModel;

	QVariant data(const QModelIndex& index, int role) const override {
		// The list's row-height hint is not the grid tile's size.
		return role == Qt::SizeHintRole ? QVariant {} : QSortFilterProxyModel::data(index, role);
	}

protected:
	bool filterAcceptsRow(int row, const QModelIndex& parent) const override {
		const auto pattern = filterRegularExpression();
		return pattern.match(sourceModel()->index(row, GAME_NAME_COLUMN, parent).data().toString()).hasMatch() ||
		       pattern.match(sourceModel()->index(row, GAME_SERIAL_COLUMN, parent).data().toString()).hasMatch();
	}
};

QPixmap ReadArtwork(const QByteArray& bytes) {
	if (bytes.isEmpty()) {
		return {};
	}
	QBuffer buffer;
	buffer.setData(bytes);
	if (!buffer.open(QIODevice::ReadOnly)) {
		return {};
	}
	QImageReader reader(&buffer);
	const auto size = reader.size();
	if (!size.isValid() || size.width() > 8192 || size.height() > 8192 ||
	    qint64(size.width()) * size.height() > 32 * 1024 * 1024) {
		return {};
	}
	reader.setAutoTransform(true);
	return QPixmap::fromImage(reader.read());
}

QPixmap LoadGameArtwork(const Configuration& info) {
	if (!info.artwork_background_path.isEmpty()) {
		const auto artwork = ReadArtwork(GameContent::ReadPath(
		    GameContent::ToPath(info.artwork_background_path), GameContent::MaxImageSize));
		if (!artwork.isNull()) {
			return artwork;
		}
	}
	if (!info.basedir.isEmpty()) {
		for (const auto& relative: {QStringLiteral("sce_sys/pic0.png"),
		                           QStringLiteral("sce_sys/pic1.png")}) {
			const auto artwork = ReadArtwork(GameContent::ReadFile(
			    info.basedir, relative, GameContent::MaxImageSize));
			if (!artwork.isNull()) {
				return artwork;
			}
		}
	}
	return {};
}

} // namespace

static void ApplyGameListStyle(Ui::ConfigurationListWidget* ui) {
	ui->cfgs_list->setAlternatingRowColors(false);
	ui->cfgs_list->setAllColumnsShowFocus(true);
	ui->cfgs_list->setIndentation(0);
	ui->cfgs_list->setMouseTracking(false);
	ui->cfgs_list->setSelectionBehavior(QAbstractItemView::SelectRows);
	ui->cfgs_list->setSelectionMode(QAbstractItemView::SingleSelection);
	ui->cfgs_list->setTextElideMode(Qt::ElideMiddle);
	ui->cfgs_list->header()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
	ui->cfgs_list->header()->setHighlightSections(false);
	ui->cfgs_list->header()->setStretchLastSection(true);

	ui->cfgs_list->setStyleSheet(QStringLiteral(
	    "QTreeWidget { background: transparent; border: 1px solid rgba(255,255,255,42); "
	    "color: #eef4ff; outline: 0; }"
	    "QTreeWidget::item { background: rgba(8,10,16,92); "
	    "border-bottom: 1px solid rgba(255,255,255,24); padding: 4px; }"
	    "QTreeWidget::item:selected { background: rgba(32,118,210,150); color: #ffffff; }"
	    "QHeaderView::section { background: rgba(22,25,31,235); color: #dce6f6; border: 0; "
	    "border-right: 1px solid rgba(255,255,255,35); border-bottom: 1px solid "
	    "rgba(255,255,255,45); "
	    "padding: 5px 6px; }"
	    "QScrollBar:vertical { background: rgba(12,14,18,150); width: 14px; margin: 0; }"
	    "QScrollBar::handle:vertical { background: rgba(220,230,245,120); min-height: 36px; }"
	    "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }"));

	ui->search_line_edit->setStyleSheet(QStringLiteral(
	    "QLineEdit { background: rgba(12,14,18,210); border: 1px solid rgba(255,255,255,42); "
	    "border-radius: 4px; color: #eef4ff; padding: 5px 8px; selection-background-color: "
	    "#267bd8; }"
	    "QLineEdit:focus { border-color: rgba(80,160,255,180); }"));
	ui->global_settings_button->setStyleSheet(QStringLiteral(
	    "QToolButton { background: rgba(255,255,255,18); border: 1px solid transparent; "
	    "border-radius: 5px; padding: 3px; }"
	    "QToolButton:hover { background: rgba(255,255,255,45); border-color: rgba(255,255,255,70); "
	    "}"
	    "QToolButton:disabled { background: transparent; }"));
	ui->edit_button->setStyleSheet(ui->global_settings_button->styleSheet());
	ui->delete_button->setStyleSheet(ui->global_settings_button->styleSheet());
	ui->input_mapping_button->setStyleSheet(ui->global_settings_button->styleSheet());
}

static void AddSaveDataDir(QStringList* dirs, QSet<QString>* seen, const QString& root,
                           const QString& title_id) {
	const auto path = QDir(root).filePath(
	    QStringLiteral("%1/%2").arg(QString::fromLatin1(SAVE_DATA_DIR), title_id));
	QDir dir(path);
	if (!dir.exists()) {
		return;
	}

	const auto absolute  = dir.absolutePath();
	auto       canonical = QFileInfo(absolute).canonicalFilePath();
	if (canonical.isEmpty()) {
		canonical = absolute;
	}
	canonical = QDir::cleanPath(canonical);

	if (!seen->contains(canonical)) {
		seen->insert(canonical);
		dirs->append(absolute);
	}
}

static QStringList GetSaveDataDirs(const Configuration& info) {
	QStringList dirs;
	if (info.title_id.trimmed().isEmpty()) {
		return dirs;
	}

	QSet<QString> seen;
	QStringList   roots({QDir::currentPath(), QCoreApplication::applicationDirPath()});

	QDir current_parent(QDir::currentPath());
	if (current_parent.cdUp()) {
		roots.append(current_parent.absolutePath());
	}

	QDir app_parent(QCoreApplication::applicationDirPath());
	if (app_parent.cdUp()) {
		roots.append(app_parent.absolutePath());
	}

	for (const auto& root: roots) {
		AddSaveDataDir(&dirs, &seen, root, info.title_id.trimmed());
	}

	return dirs;
}

ConfigurationListWidget::ConfigurationListWidget(QWidget* parent)
    : QWidget(parent), m_ui(new Ui::ConfigurationListWidget) {
	m_compatibility = new CompatibilityDatabase(
	    QCoreApplication::arguments().contains(QStringLiteral("--local")), this);
	m_ui->setupUi(this);
	ApplyGameListStyle(m_ui);

	m_ui->global_settings_button->setIcon(QIcon(QStringLiteral(":/icons/global-settings.svg")));
	m_ui->global_settings_button->setToolTip(tr("Edit global settings and game folders"));
	m_ui->input_mapping_button->setIcon(QIcon(QStringLiteral(":/icons/input-mapping.svg")));
	m_ui->input_mapping_button->setToolTip(tr("Edit global input mapping"));
	m_ui->edit_button->setIcon(QIcon(QStringLiteral(":/icons/edit-configuration.svg")));
	m_ui->delete_button->setIcon(QIcon(QStringLiteral(":/icons/remove-configuration.svg")));

	m_ui->delete_button->setEnabled(false);
	m_ui->edit_button->setEnabled(false);

	m_ui->cfgs_list->setContextMenuPolicy(Qt::CustomContextMenu);
	m_ui->cfgs_list->setIconSize(QSize(48, 48));
	m_ui->cfgs_list->setRootIsDecorated(false);
	m_ui->cfgs_list->setUniformRowHeights(true);
	m_ui->cfgs_list->setSortingEnabled(true);
	m_ui->cfgs_list->setColumnWidth(GAME_NAME_COLUMN, 320);
	m_ui->cfgs_list->setColumnWidth(GAME_SERIAL_COLUMN, 110);
	m_ui->cfgs_list->setColumnWidth(GAME_VERSION_COLUMN, 120);
	m_ui->cfgs_list->setColumnWidth(GAME_FIRMWARE_VERSION_COLUMN, 150);
	m_ui->cfgs_list->setColumnWidth(GAME_SIZE_COLUMN, 110);
	m_ui->cfgs_list->setColumnWidth(GAME_PATH_COLUMN, 320);
	m_ui->cfgs_list->setColumnWidth(GAME_STATUS_COLUMN, 150);
	m_ui->cfgs_list->setColumnWidth(GAME_COMMENT_COLUMN, 240);

	connect(m_ui->global_settings_button, &QToolButton::clicked, this,
	        &ConfigurationListWidget::edit_global_settings);
	connect(m_ui->input_mapping_button, &QToolButton::clicked, this,
	        &ConfigurationListWidget::edit_input_mapping);
	connect(m_ui->edit_button, &QToolButton::clicked, this,
	        &ConfigurationListWidget::edit_configuration);
	connect(m_ui->delete_button, &QToolButton::clicked, this,
	        &ConfigurationListWidget::delete_configuartion);
	connect(m_ui->cfgs_list, &QTreeWidget::currentItemChanged, this,
	        &ConfigurationListWidget::list_currentItemChanged);
	connect(m_ui->cfgs_list, &QTreeWidget::itemDoubleClicked, this,
	        &ConfigurationListWidget::list_itemDoubleClicked);
	connect(m_ui->cfgs_list, &QTreeWidget::customContextMenuRequested, this,
	        &ConfigurationListWidget::show_context_menu);
	connect(m_ui->search_line_edit, &QLineEdit::textChanged, this,
	        &ConfigurationListWidget::filter_configurations);
	connect(m_compatibility, &CompatibilityDatabase::Updated, this,
	        &ConfigurationListWidget::ApplyCompatibility);

	m_ui->cfgs_list->setDragDropMode(QAbstractItemView::NoDragDrop);

	// Use the tree as the single source of game identity, artwork, status and ordering.
	// The grid is a projection, not a second independently maintained game list.
	m_grid_model = new GameGridModel(this);
	m_grid_model->setSourceModel(m_ui->cfgs_list->model());
	m_ui->cfgs_grid->setModel(m_grid_model);
	m_ui->cfgs_grid->setModelColumn(GAME_NAME_COLUMN);
	m_ui->cfgs_grid->setViewMode(QListView::IconMode);
	m_ui->cfgs_grid->setFlow(QListView::LeftToRight);
	m_ui->cfgs_grid->setWrapping(true);
	m_ui->cfgs_grid->setResizeMode(QListView::Adjust);
	m_ui->cfgs_grid->setMovement(QListView::Static);
	m_ui->cfgs_grid->setSelectionMode(QAbstractItemView::SingleSelection);
	m_ui->cfgs_grid->setEditTriggers(QAbstractItemView::NoEditTriggers);
	m_ui->cfgs_grid->setDragDropMode(QAbstractItemView::NoDragDrop);
	m_ui->cfgs_grid->setWordWrap(true);
	m_ui->cfgs_grid->setContextMenuPolicy(Qt::CustomContextMenu);
	m_ui->cfgs_grid->setStyleSheet(QStringLiteral(
	    "QListView { background: transparent; border: 1px solid palette(mid); color: palette(text); }"
	    "QListView::item { background: transparent; padding: 6px; }"
	    "QListView::item:selected { background: palette(highlight); color: palette(highlighted-text); }"));
	m_ui->grid_view_button->setIcon(QIcon(QStringLiteral(":/icons/grid-view.svg")));
	m_ui->grid_view_button->setToolTip(tr("Switch between game list and grid"));
	connect(m_ui->grid_size_slider, &QSlider::valueChanged, this,
	        [this](int) { UpdateIconSize(); });
	connect(m_ui->grid_view_button, &QToolButton::toggled, this, [this](bool grid) {
		m_ui->game_views->setCurrentWidget(grid ? static_cast<QWidget*>(m_ui->cfgs_grid)
		                                         : static_cast<QWidget*>(m_ui->cfgs_list));
		SyncGridSelection();
		UpdateIconSize();
	});
	connect(m_ui->cfgs_grid->selectionModel(), &QItemSelectionModel::currentChanged,
	        this, [this](const QModelIndex& current, const QModelIndex&) {
		        if (auto* item = GridItem(current); item && !item->isHidden()) {
			        m_ui->cfgs_list->setCurrentItem(item);
		        }
	        });
	connect(m_ui->cfgs_grid, &QListView::doubleClicked, this, [this](const QModelIndex& index) {
		if (auto* item = GridItem(index)) {
			m_ui->cfgs_list->setCurrentItem(item);
			list_itemDoubleClicked(item, GAME_NAME_COLUMN);
		}
	});
	for (const auto key: {Qt::Key_Return, Qt::Key_Enter}) {
		auto* shortcut = new QShortcut(QKeySequence(key), m_ui->cfgs_grid);
		shortcut->setContext(Qt::WidgetShortcut);
		connect(shortcut, &QShortcut::activated, this, [this] {
			if (auto* item = GridItem(m_ui->cfgs_grid->currentIndex())) {
				m_ui->cfgs_list->setCurrentItem(item);
				list_itemDoubleClicked(item, GAME_NAME_COLUMN);
			}
		});
	}
	connect(m_ui->cfgs_grid, &QListView::customContextMenuRequested, this,
	        [this](const QPoint& pos) { ShowGameContextMenu(GridItem(m_ui->cfgs_grid->indexAt(pos))); });

	auto* sort_button = new QToolButton(this);
	sort_button->setText(tr("Sort"));
	sort_button->setToolTip(tr("Sort games in list and grid"));
	sort_button->setPopupMode(QToolButton::InstantPopup);
	auto* sort_menu = new QMenu(sort_button);
	for (int column = 0; column < m_ui->cfgs_list->columnCount(); ++column) {
		auto* field = sort_menu->addMenu(m_ui->cfgs_list->headerItem()->text(column));
		for (const auto order: {Qt::AscendingOrder, Qt::DescendingOrder}) {
			auto* action = field->addAction(order == Qt::AscendingOrder ? tr("Ascending") : tr("Descending"));
			connect(action, &QAction::triggered, this, [this, column, order] {
				m_ui->cfgs_list->sortItems(column, order);
				SyncGridSelection();
			});
		}
	}
	sort_button->setMenu(sort_menu);
	m_ui->viewSearchLayout->insertWidget(m_ui->viewSearchLayout->indexOf(m_ui->grid_view_button), sort_button);

	ReadSettings();
	UpdateIconSize();
	if (m_compatibility->IsLocal()) {
		m_compatibility->Load();
	}
	ScanGameDirectory();
	if (!m_compatibility->IsLocal()) {
		m_compatibility->Load();
	}
}

ConfigurationListWidget::~ConfigurationListWidget() {
	qDeleteAll(m_custom_infos);
	delete m_ui;
}

void ConfigurationListWidget::WriteSettings() {
	QFile                      file = QFile(QDir(".").absoluteFilePath(CONF_FILE_NAME));
	std::unique_ptr<QSettings> s;
	if (file.exists()) {
		s = std::make_unique<QSettings>(CONF_FILE_NAME, QSettings::IniFormat);
	} else {
#ifdef __linux__
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::UserScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#else
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::SystemScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#endif
	}

	MainDialog::WriteSettings(*s);
	ConfigurationEditDialog::WriteSettings(*s);

	s->beginGroup(CONF_LAUNCHER);
	m_game_dirs = NormalizeGameDirectories(m_game_dirs);
	s->setValue(CONF_GAME_DIRS, m_game_dirs);
	s->setValue(CONF_ADDONS_DIR, m_addons_dir);
	s->setValue("grid_view", m_ui->grid_view_button->isChecked());
	s->setValue("grid_icon_width", m_ui->grid_size_slider->value());
	s->setValue("game_sort_column", m_ui->cfgs_list->sortColumn());
	s->setValue("game_sort_descending", m_ui->cfgs_list->header()->sortIndicatorOrder() == Qt::DescendingOrder);
	s->remove(CONF_GAME_DIR);
	s->endGroup();

	s->remove(CONF_GLOBAL);
	s->beginGroup(CONF_GLOBAL);
	m_global_info.WriteSettings(s.get());
	s->endGroup();

	s->remove(CONF_SECTION_NAME);
	s->beginWriteArray(CONF_SECTION_NAME);
	int i = 0;
	for (auto it = m_custom_infos.constBegin(); it != m_custom_infos.constEnd(); ++it) {
		s->setArrayIndex(i++);
		it.value()->WriteSettings(s.get());
	}
	s->endArray();
}

void ConfigurationListWidget::ReadSettings() {
	QFile                      file = QFile(QDir(".").absoluteFilePath(CONF_FILE_NAME));
	std::unique_ptr<QSettings> s;
	if (file.exists()) {
		s = std::make_unique<QSettings>(CONF_FILE_NAME, QSettings::IniFormat);
	} else {
#ifdef __linux__
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::UserScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#else
		s = std::make_unique<QSettings>(QSettings::IniFormat, QSettings::SystemScope, CONF_ORG_NAME,
		                                CONF_APP_NAME);
#endif
	}

	m_settings_file = s->fileName();

	MainDialog::ReadSettings(*s);
	ConfigurationEditDialog::ReadSettings(*s);

	s->beginGroup(CONF_LAUNCHER);
	m_game_dirs = NormalizeGameDirectories(SettingsStringList(s->value(CONF_GAME_DIRS)));
	if (m_game_dirs.isEmpty()) {
		m_game_dirs = NormalizeGameDirectories(SettingsStringList(s->value(CONF_GAME_DIR)));
	}
	m_addons_dir = NormalizeGameDirectory(s->value(CONF_ADDONS_DIR).toString());
	m_ui->grid_size_slider->setValue(s->value("grid_icon_width", 224).toInt());
	m_ui->grid_view_button->setChecked(s->value("grid_view", false).toBool());
	const int sort_column = std::clamp(s->value("game_sort_column", GAME_NAME_COLUMN).toInt(),
	                                   0, m_ui->cfgs_list->columnCount() - 1);
	m_ui->cfgs_list->sortItems(sort_column, s->value("game_sort_descending", false).toBool()
	                                         ? Qt::DescendingOrder : Qt::AscendingOrder);
	s->endGroup();

	s->beginGroup(CONF_GLOBAL);
	if (!s->childKeys().isEmpty()) {
		m_global_info.ReadSettings(s.get());
	}
	s->endGroup();

	qDeleteAll(m_custom_infos);
	m_custom_infos.clear();

	int size = s->beginReadArray(CONF_SECTION_NAME);

	for (int i = 0; i < size; i++) {
		s->setArrayIndex(i);
		auto* info = new Configuration;
		info->ReadSettings(s.get());
		info->custom_settings = true;
		if (!info->game_path.isEmpty()) {
			m_custom_infos.insert(info->game_path, info);
		} else {
			delete info;
		}
	}
	s->endArray();
}

void ConfigurationListWidget::ApplyCompatibility() {
	const bool sorting_enabled = m_ui->cfgs_list->isSortingEnabled();
	const int  sort_column     = m_ui->cfgs_list->sortColumn();
	const auto sort_order      = m_ui->cfgs_list->header()->sortIndicatorOrder();
	m_ui->cfgs_list->setSortingEnabled(false);

	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); index++) {
		auto*       item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto& title_id = item->GetInfo().title_id;
		const auto* entry    = m_compatibility->Find(title_id);
		item->GetInfo().game_status =
		    entry != nullptr ? entry->status : Configuration::GameStatus::Unknown;
		item->GetInfo().game_comment = entry != nullptr ? entry->comment : QString();

		const QSignalBlocker blocker(item->GetStatusCombo());
		item->Update();
		item->SetCompatibilityEditable(m_compatibility->IsLocal() && !title_id.trimmed().isEmpty());
	}

	m_ui->cfgs_list->setSortingEnabled(sorting_enabled);
	if (sorting_enabled) {
		m_ui->cfgs_list->sortItems(sort_column, sort_order);
	}
}

static Configuration* CloneConfiguration(const Configuration& source) {
	auto* ret = new Configuration;
	ret->CopyFrom(source);
	return ret;
}

std::unique_ptr<Configuration>
ConfigurationListWidget::CreateConfiguration(const ConfigurationItem& item) const {
	auto        info   = std::make_unique<Configuration>();
	const auto* custom = m_custom_infos.value(item.GetInfo().game_path);
	info->CopyGameInfoFrom(item.GetInfo());
	info->CopyEmulatorSettingsFrom(custom != nullptr ? *custom : m_global_info);
	info->controller = m_global_info.controller;
	if (custom != nullptr && !custom->elf.isEmpty()) {
		info->elf = custom->elf;
	}
	info->host_input_mapping = m_global_info.host_input_mapping;
	info->addons_dir         = m_addons_dir;
	return info;
}

struct GameMetadata {
	QString title_name;
	QString title_id;
	QString gameVersion;
	QString firmwareVer;
};

static QString GetJsonString(const QJsonObject& obj, const QString& key) {
	return obj.value(key).toString().trimmed();
}

static QString GetLocalizedTitleName(const QJsonObject& root) {
	const auto localized = root.value(QStringLiteral("localizedParameters")).toObject();
	if (localized.isEmpty()) {
		return {};
	}

	const auto default_language = GetJsonString(localized, QStringLiteral("defaultLanguage"));
	if (!default_language.isEmpty()) {
		const auto title = GetJsonString(localized.value(default_language).toObject(),
		                                 QStringLiteral("titleName"));
		if (!title.isEmpty()) {
			return title;
		}
	}

	const auto english_title = GetJsonString(localized.value(QStringLiteral("en-US")).toObject(),
	                                         QStringLiteral("titleName"));
	if (!english_title.isEmpty()) {
		return english_title;
	}

	for (auto it = localized.constBegin(); it != localized.constEnd(); ++it) {
		const auto title = GetJsonString(it.value().toObject(), QStringLiteral("titleName"));
		if (!title.isEmpty()) {
			return title;
		}
	}

	return {};
}

static QString GetFirmwareVersion(const QJsonObject& root) {
	const auto encoded = GetJsonString(root, QStringLiteral("requiredSystemSoftwareVersion"));
	static const QRegularExpression version_pattern(
	    QStringLiteral("^0[xX]([0-9]{6})[0-9A-Fa-f]{10}$"));
	const auto match = version_pattern.match(encoded);
	if (!match.hasMatch()) {
		return {};
	}

	const auto digits = match.captured(1);
	bool       valid  = false;
	const int  major  = digits.left(2).toInt(&valid, 10);
	if (!valid) {
		return {};
	}

	QString    version = QStringLiteral("%1.%2").arg(major).arg(digits.mid(2, 2));
	const auto patch   = digits.mid(4, 2);
	if (patch != QStringLiteral("00")) {
		version += QStringLiteral(".") + patch;
	}

	return version;
}

static QString GetCachedImageMetadataDirectory(const QFileInfo& image) {
	const QString image_path = image.canonicalFilePath().isEmpty() ? image.absoluteFilePath()
	                                                           : image.canonicalFilePath();
	const QByteArray identity = QStringLiteral("%1\n%2\n%3")
	                                .arg(image_path, QString::number(image.size()),
	                                     QString::number(image.lastModified().toMSecsSinceEpoch()))
	                                .toUtf8();
	const QString key = QString::fromLatin1(QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
	const QString root = QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation))
	                         .filePath(QStringLiteral("image_metadata"));
	const QString cached = QDir(root).filePath(key);
	if (QFileInfo::exists(QDir(cached).filePath(QStringLiteral("sce_sys/param.json")))) {
		return cached;
	}

	if (!QDir().mkpath(root)) {
		return {};
	}
	QTemporaryDir temporary(QDir(root).filePath(QStringLiteral("extract-XXXXXX")));
	if (!temporary.isValid()) {
		return {};
	}

#ifdef _WIN32
	const QString extractor_name = QStringLiteral("kyty_naps_extractor.exe");
#else
	const QString extractor_name = QStringLiteral("kyty_naps_extractor");
#endif
	const QString extractor = QDir(QCoreApplication::applicationDirPath())
	                              .filePath(QStringLiteral("naps/") + extractor_name);
	if (!QFileInfo::exists(extractor)) {
		return {};
	}
	QProcess process;
	process.setProgram(extractor);
	process.setArguments({QStringLiteral("--image-metadata"), image.absoluteFilePath(), temporary.path()});
	process.start();
	if (!process.waitForFinished(15000)) {
		process.kill();
		process.waitForFinished();
		return {};
	}
	if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 ||
	    !QFileInfo::exists(QDir(temporary.path()).filePath(QStringLiteral("sce_sys/param.json")))) {
		return {};
	}

	if (!QDir().rename(temporary.path(), cached)) {
		return QFileInfo::exists(QDir(cached).filePath(QStringLiteral("sce_sys/param.json"))) ? cached
		                                                                                    : QString();
	}
	return cached;
}

static GameMetadata GetGameMetadata(const QString& param_file, const QString& fallback) {
	GameMetadata ret;
	ret.title_name = fallback;

	QFile param(param_file);
	if (!param.open(QIODevice::ReadOnly)) {
		return ret;
	}

	QJsonParseError parse_error;
	const auto      doc = QJsonDocument::fromJson(param.readAll(), &parse_error);
	if (parse_error.error != QJsonParseError::NoError || !doc.isObject()) {
		return ret;
	}

	const auto root  = doc.object();
	const auto title = GetLocalizedTitleName(root);
	if (!title.isEmpty()) {
		ret.title_name = title;
	}

	ret.title_id = GetJsonString(root, QStringLiteral("titleId"));
	if (ret.title_id.isEmpty()) {
		const auto content_id = GetJsonString(root, QStringLiteral("contentId"));
		if (content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_') {
			ret.title_id = content_id.mid(7, 9);
		}
	}
	ret.gameVersion = GetJsonString(root, QStringLiteral("appVersion"));
	if (ret.gameVersion.isEmpty()) {
		ret.gameVersion = GetJsonString(root, QStringLiteral("contentVersion"));
	}
	ret.firmwareVer = GetFirmwareVersion(root);

	return ret;
}

static void SetGameFiles(Configuration& info, const QString& game_dir, const QString& game_path,
                         const GameMetadata& metadata) {
	QDir game(game_dir);

	info.game_path   = game_path;
	info.basedir     = game.absolutePath();
	info.name        = metadata.title_name;
	info.title_id    = metadata.title_id;
	info.gameVersion = metadata.gameVersion;
	info.firmwareVer = metadata.firmwareVer;

	if (info.name.isEmpty()) {
		info.name = game.dirName();
	}
	if (info.elf.isEmpty()) {
		info.elf = QStringLiteral("eboot.bin");
	}
}

static Configuration* FindCustomInfo(QMap<QString, Configuration*>* custom_infos,
                                     const QString& game_path, const QString& legacy_game_path) {
	auto custom = custom_infos->find(game_path);
	if (custom != custom_infos->end()) {
		return custom.value();
	}

	custom = custom_infos->find(legacy_game_path);
	if (custom == custom_infos->end()) {
		return nullptr;
	}

	auto* info = custom.value();
	custom_infos->erase(custom);
	info->game_path = game_path;
	custom_infos->insert(game_path, info);

	return info;
}

void ConfigurationListWidget::AddGameDirectory(const QString& dir) {
	QString normalized = NormalizeGameDirectory(dir);
	if (!normalized.isEmpty() && !m_game_dirs.contains(normalized)) {
		m_game_dirs.append(normalized);
	}
}

bool ConfigurationListWidget::HasRunningGame() const {
	if (m_game_running) {
		return true;
	}
	for (int i = 0; i < m_ui->cfgs_list->topLevelItemCount(); ++i) {
		if (static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(i))->IsRunning()) {
			return true;
		}
	}
	return false;
}

bool ConfigurationListWidget::SelectGameImage(const QString& path) {
	if (HasRunningGame()) {
		QMessageBox::information(this, tr("Open game image"),
		                         tr("Close the running game before opening another image."));
		return false;
	}
	const QFileInfo image(path);
	if (!image.isFile() || !image.isReadable() || image.isSymLink() ||
	    !IsGameImagePath(image.filePath())) {
		QMessageBox::warning(this, tr("Open game image"),
		                     tr("Select an existing, readable .ffpfsc, .exfat or .zar file (not a shortcut):\n%1")
		                         .arg(image.absoluteFilePath()));
		return false;
	}
	const auto key = PathKey(image.absoluteFilePath());
	const auto select_image = [this, &key]() {
		for (int i = 0; i < m_ui->cfgs_list->topLevelItemCount(); ++i) {
			auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(i));
			if (PathKey(item->GetInfo().basedir) == key) {
				m_ui->search_line_edit->clear();
				m_ui->cfgs_list->setCurrentItem(item);
				m_ui->cfgs_list->scrollToItem(item);
				SelectItem(item);
				return true;
			}
		}
		return false;
	};
	if (select_image()) {
		return true;
	}
	AddGameDirectory(image.absolutePath());
	ScanGameDirectory();
	WriteSettings();
	if (select_image()) {
		return true;
	}
	QMessageBox::warning(this, tr("Open game image"),
	                     tr("The image could not be added to the game list:\n%1")
	                         .arg(image.absoluteFilePath()));
	return false;
}

bool ConfigurationListWidget::EnsureGameDirectory() {
	if (HasValidGameDirectory()) {
		return true;
	}

	QMessageBox::information(this, tr("Game folders"),
	                         tr("Add at least one game folder in global settings."));
	edit_global_settings();

	return HasValidGameDirectory();
}

bool ConfigurationListWidget::HasValidGameDirectory() const {
	for (const auto& dir: m_game_dirs) {
		if (!dir.isEmpty() && QDir(dir).exists()) {
			return true;
		}
	}

	return false;
}

void ConfigurationListWidget::ScanGameDirectory() {
	m_selected_item = nullptr;
	m_ui->cfgs_list->clear();
	UpdateArtwork(nullptr);
	m_ui->edit_button->setEnabled(false);
	m_ui->delete_button->setEnabled(false);

	const QString eboot_name = QStringLiteral("eboot.bin");
	QSet<QString> found_games;
	const auto add_item = [this](std::unique_ptr<Configuration> info) {
		const auto* compatibility = m_compatibility->Find(info->title_id);
		if (compatibility != nullptr) {
			info->game_status  = compatibility->status;
			info->game_comment = compatibility->comment;
		}

		auto* item = new ConfigurationItem(std::move(info), m_ui->cfgs_list);
		item->SetCompatibilityEditable(m_compatibility->IsLocal() &&
		                               !item->GetInfo().title_id.trimmed().isEmpty());
		connect(item->GetStatusCombo(), &QComboBox::currentIndexChanged, this,
		        [this, item](int /*index*/) {
			        if (!m_compatibility->IsLocal()) {
				        return;
			        }

			        const auto& title_id = item->GetInfo().title_id;
			        if (title_id.trimmed().isEmpty()) {
				        return;
			        }
			        item->GetInfo().game_status = static_cast<Configuration::GameStatus>(
			            item->GetStatusCombo()->currentData().toInt());
			        item->Update();
			        m_compatibility->SetStatus(title_id, item->GetInfo().game_status);
			        m_ui->cfgs_list->setCurrentItem(item);
			        SelectItem(item);
		        });
		connect(item->GetCommentEdit(), &QLineEdit::editingFinished, this, [this, item]() {
			if (!m_compatibility->IsLocal()) {
				return;
			}

			const auto& title_id = item->GetInfo().title_id;
			if (title_id.trimmed().isEmpty()) {
				return;
			}
			item->GetInfo().game_comment = item->GetCommentEdit()->text();
			item->Update();
			m_compatibility->SetComment(title_id, item->GetInfo().game_comment);
			m_ui->cfgs_list->setCurrentItem(item);
			SelectItem(item);
		});
	};
	const QRegularExpression image_title_id(QStringLiteral("(PPSA\\d{5}|CUSA\\d{5})"),
	                                        QRegularExpression::CaseInsensitiveOption);

	for (const auto& root_path: m_game_dirs) {
		QDir root(root_path);
		if (root_path.isEmpty() || !root.exists()) {
			continue;
		}

		QList<QDir> pending_dirs {root};

		while (!pending_dirs.isEmpty()) {
			QDir game_dir = pending_dirs.takeFirst();
			// A game image is a launchable game itself. Listing it does not
			// extract or index its potentially large contents.
			const auto files = game_dir.entryInfoList(QDir::Files | QDir::NoSymLinks);
			for (const auto& file: files) {
				if (!IsGameImagePath(file.filePath())) {
					continue;
				}
				const QString image_path = QDir::cleanPath(file.absoluteFilePath());
				const QString image_key  = PathKey(image_path);
				if (image_key.isEmpty() || found_games.contains(image_key)) {
					continue;
				}
				found_games.insert(image_key);

				auto info = std::make_unique<Configuration>();
				auto* custom = FindCustomInfo(&m_custom_infos, image_path,
				                              root.relativeFilePath(image_path));
				if (custom != nullptr) {
					info->CopyFrom(*custom);
					info->custom_settings = true;
				} else {
					info->CopyEmulatorSettingsFrom(m_global_info);
				}
				info->game_path = image_path;
				info->basedir   = image_path;
				info->elf.clear();
				info->name = file.completeBaseName();
				const auto title_match = image_title_id.match(info->name);
				info->title_id = title_match.hasMatch() ? title_match.captured(1).toUpper() : QString();
				if (title_match.hasMatch() && title_match.capturedStart() == 0) {
					const auto display_name = info->name.mid(title_match.capturedEnd())
					                              .remove(QRegularExpression(QStringLiteral("^[\\s._-]+")));
					if (!display_name.isEmpty()) {
						info->name = display_name;
					}
				}
				// The NAPS helper cannot read a ZArchive; indexing one would stall the scan.
				const QString metadata_dir =
				    IsNapsGameImagePath(file.filePath()) ? GetCachedImageMetadataDirectory(file) : QString();
				if (!metadata_dir.isEmpty()) {
					const QDir metadata_files(metadata_dir);
					const auto metadata = GetGameMetadata(
					    metadata_files.filePath(QStringLiteral("sce_sys/param.json")), info->name);
					info->name = metadata.title_name;
					if (!metadata.title_id.isEmpty()) {
						info->title_id = metadata.title_id;
					}
					info->gameVersion = metadata.gameVersion;
					info->firmwareVer = metadata.firmwareVer;
					const QString icon = metadata_files.filePath(QStringLiteral("sce_sys/icon0.png"));
					const QString background = metadata_files.filePath(QStringLiteral("sce_sys/pic0.png"));
					info->artwork_icon_path = QFileInfo::exists(icon) ? icon : QString();
					info->artwork_background_path = QFileInfo::exists(background) ? background : QString();
				}
				add_item(std::move(info));
			}

			// The configured root is a library directory. A loose eboot.bin there
			// must not prevent scanning its game subdirectories.
			if (game_dir.absolutePath() != root.absolutePath() && game_dir.exists(eboot_name)) {
				const QString game_path        = NormalizeGameDirectory(game_dir.absolutePath());
				const QString legacy_game_path = root.relativeFilePath(game_dir.absolutePath());
				const QString game_key         = PathKey(game_path);
				if (game_key.isEmpty() || found_games.contains(game_key)) {
					continue;
				}
				found_games.insert(game_key);

				auto metadata = GetGameMetadata(
				    game_dir.filePath(QStringLiteral("sce_sys/param.json")), game_dir.dirName());

				auto  info   = std::make_unique<Configuration>();
				auto* custom = FindCustomInfo(&m_custom_infos, game_path, legacy_game_path);
				if (custom != nullptr) {
					info->CopyFrom(*custom);
					info->custom_settings = true;
				} else {
					info->CopyEmulatorSettingsFrom(m_global_info);
					info->custom_settings = false;
				}

				SetGameFiles(*info, game_dir.absolutePath(), game_path, metadata);
				add_item(std::move(info));
				continue;
			}

			const auto subdirs =
			    game_dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
			for (const auto& subdir: subdirs) {
				pending_dirs.append(QDir(subdir.absoluteFilePath()));
			}
		}
	}

	m_ui->cfgs_list->sortItems(m_ui->cfgs_list->sortColumn(),
	                           m_ui->cfgs_list->header()->sortIndicatorOrder());
	UpdateIconSize();
	filter_configurations(m_ui->search_line_edit->text());
}

void ConfigurationListWidget::edit_configuration() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	ConfigurationEditDialog dlg(item->GetInfo(), this);
	dlg.setWindowTitle(tr("Edit game settings"));

	if (dlg.exec() == QDialog::Accepted) {
		item->GetInfo().custom_settings = true;
		auto game_path                  = item->GetInfo().game_path;
		delete m_custom_infos.take(game_path);
		m_custom_infos.insert(game_path, CloneConfiguration(item->GetInfo()));
		WriteSettings();
		ScanGameDirectory();
	}
}

void ConfigurationListWidget::delete_configuartion() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr || !item->GetInfo().custom_settings) {
		return;
	}

	if (QMessageBox::Yes == QMessageBox::question(this, tr("Clear custom settings"),
	                                              tr("Do you want to clear custom settings?"))) {
		ClearCustomSettings(item);
		WriteSettings();
		ScanGameDirectory();
	}
}

void ConfigurationListWidget::edit_global_settings() {
	Configuration info;
	info.CopyEmulatorSettingsFrom(m_global_info);
	info.name = tr("Global settings");

	ConfigurationEditDialog dlg(info, this);
	dlg.setWindowTitle(tr("Global settings"));
	dlg.SetGlobalSettings(m_game_dirs, m_addons_dir);
	connect(&dlg, &ConfigurationEditDialog::PreviewControllerColor, this,
	        &ConfigurationListWidget::PreviewControllerColor);
	connect(&dlg, &ConfigurationEditDialog::ImportGameSettings, this,
	        [this, &dlg]() { ImportGameSettings(&dlg); });
	connect(&dlg, &ConfigurationEditDialog::ExportGameSettings, this,
	        [this, &dlg]() { ExportGameSettings(&dlg); });

	if (dlg.exec() == QDialog::Accepted) {
		m_global_info.CopyEmulatorSettingsFrom(info);
		m_global_info.controller     = info.controller;
		const auto game_dirs         = NormalizeGameDirectories(dlg.GetGameDirectories());
		const bool game_dirs_changed = game_dirs != m_game_dirs;
		m_game_dirs                  = game_dirs;
		m_addons_dir                 = NormalizeGameDirectory(dlg.GetAddonsDirectory());
		WriteSettings();
		ScanGameDirectory();
	}
}

static bool IsGameSettingsTitleId(const QString& title_id) {
	static const QRegularExpression pattern(QStringLiteral("\\APPSA[0-9]{5}\\z"));
	return pattern.match(title_id).hasMatch();
}

void ConfigurationListWidget::ImportGameSettings(QWidget* parent) {
	const auto path = QFileDialog::getOpenFileName(parent, tr("Import game configs"), {},
	                                               tr("JSON files (*.json)"));
	if (path.isEmpty()) {
		return;
	}
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly)) {
		QMessageBox::warning(parent, tr("Import failed"), file.errorString());
		return;
	}
	const auto document = QJsonDocument::fromJson(file.readAll());
	if (!document.isObject() || document.object().isEmpty()) {
		QMessageBox::warning(
		    parent, tr("Import failed"),
		    tr("Expected a JSON object containing game configs keyed by PPSA code."));
		return;
	}
	const auto settings = document.object();
	for (auto it = settings.constBegin(); it != settings.constEnd(); ++it) {
		Configuration info;
		QString       error;
		if (!IsGameSettingsTitleId(it.key()) || !it.value().isObject() ||
		    it.value().toObject().isEmpty() ||
		    !info.SetGameSettings(it.value().toObject(), error)) {
			QMessageBox::warning(parent, tr("Import failed"),
			                     tr("Invalid game config for %1. %2").arg(it.key(), error));
			return;
		}
	}
	struct ImportedGame {
		ConfigurationItem*             item;
		std::unique_ptr<Configuration> info;
	};
	std::vector<ImportedGame> imported;
	auto                      unmatched = settings.keys();
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); ++index) {
		auto*      item     = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto title_id = item->GetInfo().title_id.trimmed().toUpper();
		if (!settings.contains(title_id)) {
			continue;
		}
		auto    info = CreateConfiguration(*item);
		QString error;
		if (!info->SetGameSettings(settings.value(title_id).toObject(), error)) {
			QMessageBox::warning(parent, tr("Import failed"),
			                     tr("Invalid game config for %1. %2").arg(title_id, error));
			return;
		}
		info->custom_settings = true;
		imported.push_back({item, std::move(info)});
		unmatched.removeAll(title_id);
	}
	auto message = imported.empty() ? tr("No matching games found in the library.")
	                                : tr("Configs will be updated for the following games:\n");
	for (const auto& game: imported) {
		message += tr("\n%1 — %2").arg(game.info->title_id.trimmed().toUpper(), game.info->name);
	}
	if (!unmatched.isEmpty()) {
		message += tr("\nGames not found: %1").arg(unmatched.join(QStringLiteral(", ")));
	}
	if (imported.empty()) {
		QMessageBox::information(parent, tr("Import game configs"), message);
		return;
	}
	QMessageBox confirmation(QMessageBox::Question, tr("Import game configs"), message,
	                         QMessageBox::Apply | QMessageBox::Cancel, parent);
	confirmation.setTextFormat(Qt::PlainText);
	confirmation.setDefaultButton(QMessageBox::Cancel);
	if (confirmation.exec() != QMessageBox::Apply) {
		return;
	}
	for (auto& [item, info]: imported) {
		const auto game_path = info->game_path;
		delete m_custom_infos.take(game_path);
		m_custom_infos.insert(game_path, info.release());
		item->GetInfo().custom_settings = true;
		item->Update();
	}
	WriteSettings();
}

void ConfigurationListWidget::ExportGameSettings(QWidget* parent) const {
	QMap<QString, const ConfigurationItem*> games;
	for (int index = 0; index < m_ui->cfgs_list->topLevelItemCount(); ++index) {
		const auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->topLevelItem(index));
		const auto& game = item->GetInfo();
		const auto  title_id = game.title_id.trimmed().toUpper();
		if (m_custom_infos.contains(game.game_path) && IsGameSettingsTitleId(title_id)) {
			games.insert(tr("%1 — %2 (%3)").arg(title_id, game.name, game.game_path), item);
		}
	}
	if (games.isEmpty()) {
		QMessageBox::information(parent, tr("Export game config"),
		                         tr("No game configs with a PPSA code were found."));
		return;
	}
	bool       accepted = false;
	const auto selected = QInputDialog::getItem(parent, tr("Export game config"), tr("Game:"),
	                                            games.keys(), 0, false, &accepted);
	if (!accepted) {
		return;
	}
	const auto& game     = games.value(selected)->GetInfo();
	const auto  title_id = game.title_id.trimmed().toUpper();
	const auto  path =
	    QFileDialog::getSaveFileName(parent, tr("Export game config"),
	                                 title_id + QStringLiteral(".json"), tr("JSON files (*.json)"));
	if (path.isEmpty()) {
		return;
	}
	const auto settings =
	    QJsonObject::fromVariantMap(m_custom_infos.value(game.game_path)->GameSettings());
	const auto data =
	    QJsonDocument(QJsonObject {{title_id, settings}}).toJson(QJsonDocument::Indented);
	QSaveFile file(path);
	if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
		QMessageBox::warning(parent, tr("Export failed"), file.errorString());
	}
}

void ConfigurationListWidget::edit_input_mapping() {
	InputMappingDialog dialog(m_global_info.host_input_mapping, m_controller_preview, this);
	if (dialog.exec() == QDialog::Accepted) {
		m_global_info.host_input_mapping = dialog.Mapping();
		WriteSettings();
	}
}

void ConfigurationListWidget::ClearCustomSettings(ConfigurationItem* item) {
	delete m_custom_infos.take(item->GetInfo().game_path);
}

void ConfigurationListWidget::run_configuration() {
	emit Run();
}

bool ConfigurationListWidget::CanViewSelectedTrophies() const {
	return m_selected_item != nullptr &&
	       TrophyViewerDialog::HasTrophyData(&m_selected_item->GetInfo());
}

void ConfigurationListWidget::ViewTrophies() {
	auto* current = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	auto* item    = current != nullptr ? current : m_selected_item;
	if (item == nullptr) {
		return;
	}

	const auto config = CreateConfiguration(*item);
	TrophyViewerDialog::ShowForGame(config.get(), m_runtime_directory, this);
}

void ConfigurationListWidget::open_game_folder() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	const QFileInfo source(item->GetInfo().basedir);
	const QDir game_dir = source.isFile() ? source.absoluteDir() : QDir(source.absoluteFilePath());
	if (!game_dir.exists()) {
		QMessageBox::warning(this, tr("Open game folder"), tr("Game folder does not exist."));
		return;
	}

	if (!QDesktopServices::openUrl(QUrl::fromLocalFile(game_dir.absolutePath()))) {
		QMessageBox::warning(this, tr("Open game folder"), tr("Could not open game folder."));
	}
}

bool ConfigurationListWidget::CanDeleteGame(const ConfigurationItem* item) const {
	if (item == nullptr || HasRunningGame() || item->IsRunning()) {
		return false;
	}
	const auto& info = item->GetInfo();
	const QFileInfo source(info.basedir);
	if (info.basedir.isEmpty() || !source.exists() || source.isSymLink()) {
		return false;
	}
	if (source.isFile()) {
		return IsGameImagePath(source.filePath());
	}
	if (!source.isDir() || QDir(source.absoluteFilePath()).isRoot() ||
	    !QFileInfo(QDir(source.absoluteFilePath()).filePath(QStringLiteral("eboot.bin"))).isFile()) {
		return false;
	}
	// Never trash a library root or a directory containing a configured library,
	// the launcher, or the user's home. Use canonical paths to resolve aliases.
	const auto key = PathKey(source.absoluteFilePath());
	QStringList protected_paths = m_game_dirs;
	protected_paths << QCoreApplication::applicationDirPath() << QDir::homePath();
	for (const auto& path: protected_paths) {
		const auto protected_key = PathKey(path);
		if (!protected_key.isEmpty() &&
		    (key == protected_key || protected_key.startsWith(key + QLatin1Char('/')))) {
			return false;
		}
	}
	return true;
}

void ConfigurationListWidget::delete_game() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (!CanDeleteGame(item)) {
		return;
	}
	const QString path = QFileInfo(item->GetInfo().basedir).absoluteFilePath();
	const QString name = item->GetInfo().name;
	const bool is_image = QFileInfo(path).isFile();
	const auto ret = QMessageBox::question(
	    this, tr("Delete game"),
	    tr("Move \"%1\" to the Recycle Bin / Trash?\n\n%2\n%3\n\n"
	       "Save data and the compressed-image cache are not deleted.\n"
	       "You can restore the game from the Recycle Bin / Trash.")
	        .arg(name, is_image ? tr("Only this game image file will be moved:")
	                            : tr("This game folder and all its contents will be moved:"), path),
	    QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
	if (ret != QMessageBox::Yes || !CanDeleteGame(item)) {
		return;
	}
	// No permanent-deletion fallback if the OS cannot recycle this path.
	if (!QFile::moveToTrash(path)) {
		QMessageBox::warning(this, tr("Delete game"),
		                     tr("Could not move the game to the Recycle Bin / Trash.\n"
		                        "No permanent deletion was attempted.\n\n%1").arg(path));
		return;
	}
	ClearCustomSettings(item);
	WriteSettings();
	ScanGameDirectory();
}

void ConfigurationListWidget::remove_save_data() {
	auto* item = static_cast<ConfigurationItem*>(m_ui->cfgs_list->currentItem());
	if (item == nullptr) {
		return;
	}

	const auto save_data_dirs = GetSaveDataDirs(item->GetInfo());
	if (save_data_dirs.isEmpty()) {
		QMessageBox::information(this, tr("Remove save data"),
		                         tr("No save data folder found for this game."));
		return;
	}

	const auto title =
	    !item->GetInfo().name.isEmpty() ? item->GetInfo().name : item->GetInfo().title_id;
	const auto text =
	    tr("Remove save data for \"%1\"?\n\nThis will delete:\n%2\n\nThis cannot be undone.")
	        .arg(title, save_data_dirs.join(QLatin1Char('\n')));

	if (QMessageBox::Yes != QMessageBox::question(this, tr("Remove save data"), text)) {
		return;
	}

	QStringList failed_dirs;
	for (const auto& path: save_data_dirs) {
		QDir dir(path);
		if (dir.exists() && !dir.removeRecursively()) {
			failed_dirs.append(path);
		}
	}

	if (!failed_dirs.isEmpty()) {
		QMessageBox::warning(this, tr("Remove save data"),
		                     tr("Could not remove:\n%1").arg(failed_dirs.join(QLatin1Char('\n'))));
	}
}

void ConfigurationListWidget::filter_configurations(const QString& text) {
	const auto query              = text.trimmed();
	const bool has_query          = !query.isEmpty();
	bool       selection_is_shown = false;

	for (int item_index = 0; item_index < m_ui->cfgs_list->topLevelItemCount(); item_index++) {
		auto* item = m_ui->cfgs_list->topLevelItem(item_index);
		if (item == nullptr) {
			continue;
		}

		const bool match = !has_query ||
		                   item->text(GAME_NAME_COLUMN).contains(query, Qt::CaseInsensitive) ||
		                   item->text(GAME_SERIAL_COLUMN).contains(query, Qt::CaseInsensitive);
		item->setHidden(!match);

		if (match && item == m_selected_item) {
			selection_is_shown = true;
		}
	}

	if (m_selected_item != nullptr && !selection_is_shown) {
		m_ui->cfgs_list->clearSelection();
		m_ui->cfgs_list->setCurrentItem(nullptr);
		SelectItem(nullptr);
	}
	{
		const QSignalBlocker blocker(m_ui->cfgs_grid->selectionModel());
		m_grid_model->setFilterRegularExpression(QRegularExpression(
		    QRegularExpression::escape(query), QRegularExpression::CaseInsensitiveOption));
	}
	SyncGridSelection();
}

ConfigurationItem* ConfigurationListWidget::GridItem(const QModelIndex& index) const {
	const auto source = m_grid_model->mapToSource(index);
	return source.isValid() ? static_cast<ConfigurationItem*>(m_ui->cfgs_list->itemFromIndex(source))
	                        : nullptr;
}

void ConfigurationListWidget::SyncGridSelection() {
	if (!m_grid_model) {
		return;
	}
	const QSignalBlocker blocker(m_ui->cfgs_grid->selectionModel());
	const auto source = m_selected_item && !m_selected_item->isHidden()
	                      ? m_ui->cfgs_list->indexFromItem(m_selected_item, GAME_NAME_COLUMN)
	                      : QModelIndex {};
	const auto index = m_grid_model->mapFromSource(source);
	m_ui->cfgs_grid->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
	if (index.isValid() && m_ui->grid_view_button->isChecked()) {
		m_ui->cfgs_grid->scrollTo(index);
	}
}

void ConfigurationListWidget::UpdateIconSize() {
	const int width = m_ui->grid_size_slider->value();
	const int list_size = std::max(64, width / 2);
	m_ui->cfgs_list->setIconSize(QSize(list_size, list_size));
	if (m_ui->cfgs_list->columnWidth(GAME_NAME_COLUMN) < list_size + 160) {
		m_ui->cfgs_list->setColumnWidth(GAME_NAME_COLUMN, list_size + 160);
	}
	for (int i = 0; i < m_ui->cfgs_list->topLevelItemCount(); ++i) {
		m_ui->cfgs_list->topLevelItem(i)->setSizeHint(GAME_NAME_COLUMN, QSize(0, std::max(36, list_size + 12)));
	}
	m_ui->cfgs_list->doItemsLayout();
	// PS5 icon0 artwork is square. A 16:9 decoration box shrank square icons
	// to 56% of the requested width even at the old slider's largest setting.
	m_ui->cfgs_grid->setIconSize(QSize(width, width));
	m_ui->cfgs_grid->setGridSize(QSize(width + 20, width + 56));
	m_ui->cfgs_grid->doItemsLayout();
	m_ui->grid_size_slider->setToolTip(tr("Game icon size: %1 px").arg(
	    m_ui->grid_view_button->isChecked() ? width : list_size));
}

void ConfigurationListWidget::UpdateArtwork(const ConfigurationItem* item) {
	const auto key = item ? item->GetInfo().basedir + QLatin1Char('\n') +
	                            item->GetInfo().artwork_background_path : QString {};
	if (key != m_artwork_key) {
		m_artwork_key = key;
		m_artwork = item ? LoadGameArtwork(item->GetInfo()) : QPixmap {};
	}
	m_ui->cfgs_list->SetBackgroundImage(key, m_artwork);
	m_ui->cfgs_grid->SetBackgroundImage(key, m_artwork);
}

void ConfigurationListWidget::SelectItem(QTreeWidgetItem* witem) {
	auto* item = static_cast<ConfigurationItem*>(witem);
	if (item == nullptr) {
		m_selected_item = nullptr;
		UpdateArtwork(nullptr);
		SyncGridSelection();
		m_ui->edit_button->setEnabled(false);
		m_ui->delete_button->setEnabled(false);
		emit Select();
		return;
	}

	m_ui->delete_button->setEnabled(!item->IsRunning() && item->GetInfo().custom_settings);
	m_ui->edit_button->setEnabled(!item->IsRunning());

	m_selected_item = item;
	UpdateArtwork(item);
	SyncGridSelection();

	emit Select();
}

void ConfigurationListWidget::list_currentItemChanged(QTreeWidgetItem* current,
                                                      QTreeWidgetItem* /*previous*/) {
	SelectItem(current);
}

void ConfigurationListWidget::list_itemDoubleClicked(QTreeWidgetItem* witem, int /*column*/) {
	SelectItem(witem);
	if (m_run_enabled) {
		emit Run();
	}
}

void ConfigurationListWidget::show_context_menu(const QPoint& pos) {
	ShowGameContextMenu(static_cast<ConfigurationItem*>(m_ui->cfgs_list->itemAt(pos)));
}

void ConfigurationListWidget::ShowGameContextMenu(ConfigurationItem* item) {
	if (item != nullptr) {
		m_ui->cfgs_list->setCurrentItem(item);
		SelectItem(item);
	}

	QMenu      menu;
	const auto save_data_dirs = item != nullptr ? GetSaveDataDirs(item->GetInfo()) : QStringList();
	const bool has_trophy_data =
	    item != nullptr && TrophyViewerDialog::HasTrophyData(&item->GetInfo());

	QAction* action_run = menu.addAction(tr("Run"), this, SLOT(run_configuration()));
	QAction* action_open_folder =
	    menu.addAction(style()->standardIcon(QStyle::SP_DirOpenIcon), tr("Open game folder"), this,
	                   SLOT(open_game_folder()));
	QAction* action_view_trophies = menu.addAction(
	    style()->standardIcon(QStyle::SP_FileDialogContentsView), tr("View trophies..."));
	connect(action_view_trophies, &QAction::triggered, this,
	        &ConfigurationListWidget::ViewTrophies);
	QAction* action_view_log = menu.addAction(
	    style()->standardIcon(QStyle::SP_FileDialogListView), tr("View log..."));
	connect(action_view_log, &QAction::triggered, this, [this, item]() {
		LogViewerDialog::ShowForGame(item != nullptr ? &item->GetInfo() : nullptr, this);
	});
	QAction* action_patches = menu.addAction(tr("Patches (experimental)..."));
	connect(action_patches, &QAction::triggered, this, [this, item]() {
		if (item != nullptr) {
			auto* dialog = new PatchesDialog(item->GetInfo(), this);
			dialog->show();
		}
	});
	action_patches->setVisible(item != nullptr &&
	                           Cheats::IsSupportedTitleId(item->GetInfo().title_id));
	QAction* action_addcont = menu.addAction(
	    style()->standardIcon(QStyle::SP_DirIcon), tr("Additional Content..."));
	connect(action_addcont, &QAction::triggered, this,
	        [this, item = QPointer<ConfigurationItem>(item)]() {
		        if (item != nullptr) {
			        auto* dialog = new AdditionalContentDialog(item->GetInfo(), m_addons_dir, this);
			        dialog->show();
		        }
	        });
	action_addcont->setEnabled(item != nullptr);
	QAction* action_remove_save_data =
	    menu.addAction(style()->standardIcon(QStyle::SP_DialogDiscardButton),
	                   tr("Remove save data..."), this, SLOT(remove_save_data()));
	menu.addSeparator();
	QAction* action_edit =
	    menu.addAction(style()->standardIcon(QStyle::SP_FileIcon), tr("Edit game settings..."),
	                   this, SLOT(edit_configuration()));
	QAction* action_delete =
	    menu.addAction(style()->standardIcon(QStyle::SP_DialogDiscardButton),
	                   tr("Clear custom settings"), this, SLOT(delete_configuartion()));
	menu.addSeparator();
	QAction* action_delete_game =
	    menu.addAction(style()->standardIcon(QStyle::SP_TrashIcon), tr("Delete game..."),
	                   this, SLOT(delete_game()));

	if (item == nullptr) {
		menu.addSeparator();
		/*QAction *action_global = */ menu.addAction(
		    style()->standardIcon(QStyle::SP_FileDialogDetailedView), tr("Global settings..."),
		    this, SLOT(edit_global_settings()));
		QAction* action_global_log = menu.addAction(
		    style()->standardIcon(QStyle::SP_FileDialogListView), tr("View log..."));
		connect(action_global_log, &QAction::triggered, this,
		        [this]() { LogViewerDialog::ShowGlobal(this); });
	}

	if (item != nullptr) {
		action_run->setDisabled(item->IsRunning());
		const QFileInfo source(item->GetInfo().basedir);
		action_open_folder->setDisabled(!source.isFile() && !QDir(source.absoluteFilePath()).exists());
		action_view_trophies->setDisabled(!has_trophy_data);
		action_remove_save_data->setDisabled(item->IsRunning() || save_data_dirs.isEmpty());
		action_edit->setDisabled(item->IsRunning());
		action_delete->setDisabled(item->IsRunning() || !item->GetInfo().custom_settings);
		action_delete_game->setDisabled(!CanDeleteGame(item));
	} else {
		action_run->setDisabled(true);
		action_open_folder->setDisabled(true);
		action_view_trophies->setDisabled(true);
		action_remove_save_data->setDisabled(true);
		action_edit->setDisabled(true);
		action_delete->setDisabled(true);
		action_delete_game->setDisabled(true);
	}

	if (!m_run_enabled) {
		action_run->setDisabled(true);
	}

	menu.exec(QCursor::pos());
}

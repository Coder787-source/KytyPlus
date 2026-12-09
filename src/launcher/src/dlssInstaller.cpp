#include "dlssInstaller.h"
#include "configuration.h"

#if !defined(__APPLE__) && QT_CONFIG(vulkan)

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QDialog>
#include <QProgressBar>
#include <QLabel>
#include <QVBoxLayout>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVulkanInstance>
#include <QVulkanWindow>
#include <algorithm>

namespace {
constexpr auto revision = "9981c6350dc58c0ce21f024fd65e31e851c31689";
constexpr auto version = "310.9.16";
#if defined(_WIN32)
constexpr auto file_name = "nvngx_dlss.dll";
constexpr auto relative_path = "lib/Windows_x86_64/rel/nvngx_dlss.dll";
constexpr qint64 expected_size = 58956912;
constexpr auto expected_blob = "23c4672e4a31ef303e8f98ff4f0d146bd1718ccf";
#else
constexpr auto file_name = "libnvidia-ngx-dlss.so.310.9.16";
constexpr auto relative_path = "lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16";
constexpr qint64 expected_size = 59481944;
constexpr auto expected_blob = "c0d8c62499ba768b125243a975dd8bc861d46dee";
#endif

QByteArray BlobHeader(qint64 size) {
	QByteArray header = "blob " + QByteArray::number(size);
	header.append('\0');
	return header;
}

bool Verified(const QString& path) {
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly) || file.size() != expected_size) {
		return false;
	}
	QCryptographicHash hash(QCryptographicHash::Sha1);
	hash.addData(BlobHeader(expected_size));
	return hash.addData(&file) && hash.result().toHex() == expected_blob;
}

bool HasRtx(const Configuration& config) {
	QVulkanInstance instance;
	instance.setApiVersion(QVersionNumber(1, 3, 0));
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
	instance.setFlags(QVulkanInstance::NoPortabilityDrivers);
#endif
	if (!instance.create()) {
		return false;
	}
	QVulkanWindow window;
	window.setVulkanInstance(&instance);
	const auto devices = window.availablePhysicalDevices();
	const auto is_rtx = [](const VkPhysicalDeviceProperties& device) {
		return device.vendorID == 0x10deu &&
		       QString::fromUtf8(device.deviceName).contains(QStringLiteral("RTX"), Qt::CaseInsensitive);
	};
	if (config.gpu_index >= 0 && config.gpu_index < devices.size()) {
		return is_rtx(devices.at(config.gpu_index));
	}
	return std::any_of(devices.cbegin(), devices.cend(), is_rtx);
}

bool HasInstalledModel(const QString& path) {
	if (path.isEmpty()) {
		return false;
	}
	const QDir directory(path);
#if defined(_WIN32)
	const QFileInfo model(directory.filePath(QStringLiteral("nvngx_dlss.dll")));
	return model.isFile() && model.isReadable();
#else
	return !directory.entryList({QStringLiteral("libnvidia-ngx-dlss.so"),
	                             QStringLiteral("libnvidia-ngx-dlss.so.*")},
	                            QDir::Files | QDir::Readable).isEmpty();
#endif
}

QString FindInstalledModel(const QString& executable) {
	QStringList directories {QFileInfo(executable).absolutePath()};
#if defined(_WIN32)
	QSettings registry(QStringLiteral("HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore"),
	                   QSettings::NativeFormat);
	directories << registry.value(QStringLiteral("NGXPath")).toString();
#else
	directories << QStringLiteral("/usr/lib/x86_64-linux-gnu") << QStringLiteral("/usr/lib64")
	            << QStringLiteral("/usr/lib") << QStringLiteral("/usr/local/lib");
#endif
	for (const auto& directory: directories) {
		if (HasInstalledModel(directory)) {
			return directory;
		}
	}
	return {};
}

bool Consent(QWidget* parent) {
	const QUrl license(QStringLiteral("https://github.com/NVIDIA/DLSS/blob/%1/LICENSE.txt")
	                       .arg(QString::fromLatin1(revision)));
	QMessageBox dialog(QMessageBox::Question, QObject::tr("Install NVIDIA DLSS"),
	    QObject::tr("No DLSS Super Resolution library was found. Download NVIDIA DLSS %1 (%2 MB) directly from NVIDIA's official GitHub repository?\n\n"
	                 "This proprietary runtime is subject to NVIDIA's RTX SDK license. Read the license before accepting. "
	                 "If you are under the legal age of majority, your parent or legal guardian must consent. "
	                 "The file is stored locally, verified, and reused for future launches. Declining keeps the existing fallback.")
	        .arg(QString::fromLatin1(version)).arg(expected_size / 1000000),
	    QMessageBox::NoButton, parent);
	auto* read = dialog.addButton(QObject::tr("Read NVIDIA license"), QMessageBox::ActionRole);
	auto* install = dialog.addButton(QObject::tr("Accept terms and download"), QMessageBox::AcceptRole);
	auto* decline = dialog.addButton(QObject::tr("Not now"), QMessageBox::RejectRole);
	dialog.setDefaultButton(decline);
	dialog.setEscapeButton(decline);
	for (;;) {
		dialog.exec();
		if (dialog.clickedButton() == read) {
			QDesktopServices::openUrl(license);
			continue;
		}
		return dialog.clickedButton() == install;
	}
}

bool Download(const QString& path, QWidget* parent, QString& error) {
	QSaveFile file(path);
	file.setDirectWriteFallback(false);
	if (!file.open(QIODevice::WriteOnly)) {
		error = file.errorString();
		return false;
	}
	QCryptographicHash hash(QCryptographicHash::Sha1);
	hash.addData(BlobHeader(expected_size));
	QNetworkAccessManager network;
	QNetworkRequest request(QUrl(QStringLiteral("https://raw.githubusercontent.com/NVIDIA/DLSS/%1/%2")
	                                .arg(QString::fromLatin1(revision), QString::fromLatin1(relative_path))));
	request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
	request.setTransferTimeout(30000);
	QNetworkReply* reply = network.get(request);
	reply->setReadBufferSize(256 * 1024);
	QEventLoop loop;
	QTimer deadline;
	deadline.setSingleShot(true);
	QDialog progress(parent);
	progress.setWindowTitle(QObject::tr("NVIDIA DLSS"));
	progress.setWindowModality(Qt::ApplicationModal);
	auto* layout = new QVBoxLayout(&progress);
	layout->addWidget(new QLabel(QObject::tr("Downloading verified NVIDIA DLSS runtime..."), &progress));
	auto* bar = new QProgressBar(&progress);
	bar->setRange(0, static_cast<int>((expected_size + 1023) / 1024));
	layout->addWidget(bar);
	auto* cancel = new QPushButton(QObject::tr("Cancel"), &progress);
	layout->addWidget(cancel);
	QObject::connect(cancel, &QPushButton::clicked, &progress, &QDialog::reject);
	qint64 received = 0;
	const auto fail = [&](const QString& message) {
		if (error.isEmpty()) {
			error = message;
		}
		reply->abort();
	};
	const auto drain = [&] {
		while (error.isEmpty() && reply->bytesAvailable() > 0) {
			const auto chunk = reply->read(256 * 1024);
			if (chunk.isEmpty()) {
				break;
			}
			if (chunk.size() > expected_size - received) {
				fail(QObject::tr("Unexpected runtime size."));
				return;
			}
			if (file.write(chunk) != chunk.size()) {
				fail(file.errorString());
				return;
			}
			hash.addData(chunk);
			received += chunk.size();
			bar->setValue(static_cast<int>(received / 1024));
		}
	};
	QObject::connect(reply, &QNetworkReply::readyRead, &loop, drain);
	QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
	QObject::connect(&progress, &QDialog::rejected, &loop, [&] {
		fail(QObject::tr("Download cancelled."));
	});
	QObject::connect(&deadline, &QTimer::timeout, &loop, [&] {
		fail(QObject::tr("Download timed out."));
	});
	deadline.start(5 * 60 * 1000);
	progress.show();
	if (!reply->isFinished()) {
		loop.exec();
	}
	deadline.stop();
	drain();
	progress.hide();
	if (error.isEmpty() && (reply->error() != QNetworkReply::NoError ||
	    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)) {
		error = reply->errorString();
	}
	if (error.isEmpty() &&
	    (received != expected_size || hash.result().toHex() != expected_blob)) {
		error = QObject::tr("The NVIDIA runtime did not match the pinned official Git blob.");
	}
	if (!error.isEmpty()) {
		file.cancelWriting();
		return false;
	}
	if (!file.commit()) {
		error = file.errorString();
		return false;
	}
	return true;
}
} // namespace

QString DlssInstaller::Prepare(const Configuration& configuration, const QString& executable, QWidget* parent) {
	if (!configuration.ps5_pro_enabled || !configuration.dlss_enabled ||
	    !configuration.dlss_folder.trimmed().isEmpty() || !HasRtx(configuration)) {
		return {};
	}
	// Prefer a previously verified local download; never overwrite a user-provided model.
	const QString root = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
	const QString cache = root.isEmpty() ? QString() :
	    QDir(root).filePath(QStringLiteral("KytyPlus/NGX/models/%1").arg(QString::fromLatin1(version)));
	const QString path = cache.isEmpty() ? QString() : QDir(cache).filePath(QString::fromLatin1(file_name));
	if (!path.isEmpty() && Verified(path)) {
		return cache;
	}
	const auto installed = FindInstalledModel(executable);
	if (!installed.isEmpty()) {
		return installed;
	}
	if (cache.isEmpty() || !Consent(parent)) {
		return {};
	}
	if (!QDir().mkpath(cache)) {
		QMessageBox::warning(parent, QObject::tr("NVIDIA DLSS"),
		                     QObject::tr("Cannot create the local runtime cache. Continuing with NGX discovery."));
		return {};
	}
	QLockFile lock(QDir(cache).filePath(QStringLiteral("download.lock")));
	if (!lock.tryLock(0)) {
		QMessageBox::information(parent, QObject::tr("NVIDIA DLSS"),
		                         QObject::tr("Another instance is preparing the runtime. Continuing without this download."));
		return {};
	}
	if (Verified(path)) {
		return cache;
	}
	QString error;
	if (!Download(path, parent, error)) {
		QMessageBox::warning(parent, QObject::tr("NVIDIA DLSS"),
		                     QObject::tr("%1\nContinuing with NGX discovery or linear PSSR scaling.").arg(error));
		return {};
	}
	return cache;
}

#else

QString DlssInstaller::Prepare(const Configuration&, const QString&, QWidget*) {
	return {};
}

#endif

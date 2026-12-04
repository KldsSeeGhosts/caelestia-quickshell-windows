#pragma once

#include <memory>

#include <qhash.h>
#include <qobject.h>
#include <qqmlintegration.h>
#include <qstring.h>
#include <qtmetamacros.h>
#include <qvariant.h>

namespace qs::windows::sys {

struct AppActionInfo {
	QString token;
	QString name;
	QString target;
	QString linkTarget;
	QString shortcutPath;
	QString packageFamilyName;
	QString executionAlias;
	QString elevationTarget;
	bool packaged = false;
	bool allowAppsFolderElevation = false;
	bool canRunAsAdmin = false;
	bool canOpenLocation = false;
	bool canUninstall = false;
};

class AppActions: public QObject {
	Q_OBJECT;
	QML_ELEMENT;
	QML_SINGLETON;
	Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
	Q_PROPERTY(quint64 catalogGeneration READ catalogGeneration NOTIFY catalogGenerationChanged)

public:
	enum class ActionResult : quint8 {
		Started,
		Cancelled,
		Refused,
		NotSupported,
		Queued,
	};
	Q_ENUM(ActionResult)

	explicit AppActions(QObject* parent = nullptr);
	~AppActions() override;

	[[nodiscard]] QString lastError() const { return this->mLastError; }
	[[nodiscard]] quint64 catalogGeneration() const { return this->mCatalogGeneration; }

	Q_INVOKABLE QVariantMap info(const QString& entryId);
	Q_INVOKABLE bool runAsAdmin(const QString& entryId, QObject* parentWindow = nullptr);
	Q_INVOKABLE QVariantMap runAsAdminDetailed(const QString& entryId, QObject* parentWindow = nullptr);
	// Open returns Queued and reports completion via shellActionFinished.
	// Runas returns its result synchronously so parentWindow still owns consent.
	Q_INVOKABLE QVariantMap launchShellAction(const QVariantMap& spec, QObject* parentWindow = nullptr);
	Q_INVOKABLE bool isInlineSudoEnabled() const;
	Q_INVOKABLE bool openFileLocation(const QString& entryId);
	Q_INVOKABLE bool openProperties(const QString& entryId, QObject* parentWindow = nullptr);
	Q_INVOKABLE bool openAppSettings(const QString& entryId);
	Q_INVOKABLE bool uninstall(const QString& entryId);

signals:
	void lastErrorChanged();
	void catalogGenerationChanged();
	void appInfoUpdated(
	    const QString& entryId,
	    quint64 requestId,
	    quint64 catalogGeneration,
	    const QVariantMap& info
	);
	void shellActionFinished(quint64 requestId, const QString& status, const QString& error);

private:
	struct DiscoveryBridge;

	struct DiscoveryResult {
		QString entryId;
		QString token;
		quint64 requestId = 0;
		quint64 catalogGeneration = 0;
		bool canOpenProperties = false;
		bool evicted = false;
	};

	struct InFlightDiscovery {
		quint64 requestId = 0;
		quint64 catalogGeneration = 0;
		QString token;
	};

	AppActionInfo details(const QString& entryId);
	void setLastError(const QString& error);
	void syncCatalogGeneration();
	void invalidateCatalog();
	quint64 schedulePropertiesDiscovery(const QString& entryId, const AppActionInfo& app);
	void handleDiscoveryFinished(const DiscoveryResult& result);

	QHash<QString, AppActionInfo> mCache;
	QHash<QString, InFlightDiscovery> mInFlightDiscoveries;
	std::shared_ptr<DiscoveryBridge> mDiscoveryBridge;
	quint64 mCatalogGeneration = 0;
	QString mLastError;
};

} // namespace qs::windows::sys

#include <algorithm>
#include <memory>
#include <vector>

#include <qlist.h>
#include <qobject.h>
#include <qqmlcomponent.h>
#include <qqmlengine.h>
#include <qsignalspy.h>
#include <qtest.h>

#include "../../core/model.hpp"

namespace {
using Objects = QList<QObject*>;

struct Pool {
	explicit Pool(qsizetype count) {
		for (qsizetype i = 0; i < count; i++) {
			this->owned.push_back(std::make_unique<QObject>());
			this->objects.append(this->owned.back().get());
		}
	}

	std::vector<std::unique_ptr<QObject>> owned;
	Objects objects;
};

// Rebuilds a list from the row signals alone, as an attached view does.
struct RowMirror {
	explicit RowMirror(ObjectModel<QObject>& model): rows(model.values()) {
		QObject::connect(
		    &model,
		    &QAbstractItemModel::rowsInserted,
		    &this->context,
		    [this, &model](const QModelIndex&, int first, int last) {
			    for (auto i = first; i <= last; i++) this->rows.insert(i, model.values().at(i));
		    }
		);
		QObject::connect(
		    &model,
		    &QAbstractItemModel::rowsRemoved,
		    &this->context,
		    [this](const QModelIndex&, int first, int last) {
			    this->rows.remove(first, last - first + 1);
		    }
		);
	}

	Objects rows;
	QObject context;
};
} // namespace

class ObjectModelTest: public QObject {
	Q_OBJECT;

private slots:
	void singleChangesStillNotify() {
		Pool pool(3);
		ObjectModel<QObject> model(nullptr);
		QSignalSpy values(&model, &UntypedObjectModel::valuesChanged);

		for (auto* object: pool.objects) model.insertObject(object);
		QCOMPARE(values.count(), 3);
		model.removeAt(0);
		QCOMPARE(values.count(), 4);
		QVERIFY(model.removeObject(pool.objects.at(2)));
		QCOMPARE(values.count(), 5);
		QVERIFY(!model.removeObject(pool.objects.at(2)));
		QCOMPARE(values.count(), 5);
		QCOMPARE(model.values(), Objects {pool.objects.at(1)});
	}

	void diffNotifiesOnceWithTheFinalState_data() {
		QTest::addColumn<int>("count");
		QTest::newRow("200") << 200;
		QTest::newRow("500") << 500;
		QTest::newRow("2000") << 2000;
	}

	void diffNotifiesOnceWithTheFinalState() {
		QFETCH(int, count);
		Pool pool(count + 1);
		auto initial = pool.objects.first(count);
		auto reversed = pool.objects;
		std::ranges::reverse(reversed);

		ObjectModel<QObject> model(nullptr);
		RowMirror mirror(model);
		QSignalSpy values(&model, &UntypedObjectModel::valuesChanged);
		QSignalSpy inserted(&model, &UntypedObjectModel::objectInsertedPost);
		QSignalSpy removed(&model, &UntypedObjectModel::objectRemovedPost);
		Objects seen;
		connect(&model, &UntypedObjectModel::valuesChanged, &model, [&] { seen = model.values(); });

		// Fill, grow by one in a completely different order, shrink, clear.
		const auto steps = QList<Objects> {initial, reversed, initial, {}};
		for (qsizetype i = 0; i < steps.length(); i++) {
			model.diffUpdate(steps.at(i));
			QCOMPARE(values.count(), i + 1);
			QCOMPARE(seen, steps.at(i));
			QCOMPARE(model.values(), steps.at(i));
			QCOMPARE(mirror.rows, steps.at(i));
			QCOMPARE(inserted.count() - removed.count(), steps.at(i).length());
			if (i == 0) QCOMPARE(inserted.count(), count);
		}
	}

	void unchangedDiffIsSilent() {
		Pool pool(5);
		ObjectModel<QObject> model(nullptr);
		QSignalSpy values(&model, &UntypedObjectModel::valuesChanged);
		QSignalSpy rows(&model, &QAbstractItemModel::rowsInserted);

		model.diffUpdate({});
		QCOMPARE(values.count(), 0);
		model.diffUpdate(pool.objects);
		model.diffUpdate(pool.objects);
		QCOMPARE(values.count(), 1);
		QCOMPARE(rows.count(), 5);
	}

	void bindingsEvaluateOncePerDiff() {
		Pool pool(200);
		ObjectModel<QObject> model(nullptr);
		QQmlEngine engine;
		QQmlComponent component(&engine);
		component.setData(
		    "import QtQml\n"
		    "QtObject {\n"
		    "  required property QtObject model\n"
		    "  readonly property var evaluations: ({count: 0})\n"
		    "  readonly property int length: { evaluations.count++; return model.values.length; }\n"
		    "  function evaluationCount(): int { return evaluations.count; }\n"
		    "}",
		    QUrl()
		);
		std::unique_ptr<QObject> object(component.createWithInitialProperties(
		    {{"model", QVariant::fromValue(static_cast<QObject*>(&model))}}
		));
		QVERIFY2(object, qPrintable(component.errorString()));

		auto evaluations = [&] {
			int count = -1;
			QMetaObject::invokeMethod(object.get(), "evaluationCount", qReturnArg(count));
			return count;
		};

		QCOMPARE(object->property("length").toInt(), 0);
		const auto before = evaluations();
		QVERIFY(before > 0);
		model.diffUpdate(pool.objects);
		QCOMPARE(object->property("length").toInt(), 200);
		QCOMPARE(evaluations(), before + 1);
	}

	// A row handler that changes the same model gets its own notification, and
	// the diff still ends with one that shows the final state.
	void handlersCanChangeTheModelDuringADiff_data() {
		QTest::addColumn<bool>("nestedDiff");
		QTest::newRow("insertObject") << false;
		QTest::newRow("diffUpdate") << true;
	}

	void handlersCanChangeTheModelDuringADiff() {
		QFETCH(bool, nestedDiff);
		Pool pool(4);
		auto* extra = pool.objects.at(3);
		auto target = pool.objects.first(3);

		ObjectModel<QObject> model(nullptr);
		RowMirror mirror(model);
		QSignalSpy values(&model, &UntypedObjectModel::valuesChanged);
		QList<Objects> seen;
		connect(&model, &UntypedObjectModel::valuesChanged, &model, [&] {
			seen.append(model.values());
		});

		auto nested = false;
		connect(&model, &UntypedObjectModel::objectInsertedPost, &model, [&](QObject* object) {
			if (nested || object != target.at(1)) return;
			nested = true;

			if (nestedDiff) model.diffUpdate({target.at(0), target.at(1), extra});
			else model.insertObject(extra);
		});

		model.diffUpdate(target);
		QVERIFY(nested);
		QCOMPARE(values.count(), 2);
		QCOMPARE(seen.first(), (Objects {target.at(0), target.at(1), extra}));
		QCOMPARE(seen.last(), (Objects {target.at(0), target.at(1), target.at(2), extra}));
		QCOMPARE(model.values(), seen.last());
		QCOMPARE(mirror.rows, seen.last());

		// Nothing is left suppressed afterwards.
		model.removeObject(extra);
		QCOMPARE(values.count(), 3);
		model.insertObject(extra);
		QCOMPARE(values.count(), 4);
	}

	void valuesHandlerCanStartAnotherDiff() {
		Pool pool(3);
		ObjectModel<QObject> model(nullptr);
		QSignalSpy values(&model, &UntypedObjectModel::valuesChanged);
		connect(&model, &UntypedObjectModel::valuesChanged, &model, [&] {
			if (model.values().length() == 3) model.diffUpdate({pool.objects.at(2)});
		});

		model.diffUpdate(pool.objects);
		QCOMPARE(values.count(), 2);
		QCOMPARE(model.values(), Objects {pool.objects.at(2)});
	}
};

QTEST_GUILESS_MAIN(ObjectModelTest)
#include "object_model_test.moc"
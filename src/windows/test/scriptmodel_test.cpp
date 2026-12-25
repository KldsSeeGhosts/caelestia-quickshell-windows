#include <algorithm>
#include <functional>
#include <iterator>

#include <qabstractitemmodel.h>
#include <qabstractitemmodeltester.h>
#include <qjsengine.h>
#include <qjsvalue.h>
#include <qlist.h>
#include <qnumeric.h>
#include <qobject.h>
#include <qrandom.h>
#include <qsignalspy.h>
#include <qstringlist.h>
#include <qtest.h>

#include "../../core/scriptmodel.hpp"

namespace {

using Values = QList<QJSValue>;
using ValueEq = std::function<bool(const QJSValue&, const QJSValue&)>;

class Entry: public QObject {
	Q_OBJECT;
	Q_PROPERTY(QJSValue k READ key CONSTANT);

public:
	explicit Entry(QJSValue key, QObject* parent): QObject(parent), mKey(std::move(key)) {}

	[[nodiscard]] QJSValue key() const {
		Entry::reads++;
		if (Entry::onRead) Entry::onRead();
		return this->mKey;
	}

	static inline qsizetype reads = 0;
	static inline std::function<void()> onRead;

private:
	QJSValue mKey;
};

QString op(const char* name, qsizetype first, qsizetype last, qsizetype dest = -1) {
	return QStringLiteral("%1 %2-%3>%4").arg(name).arg(first).arg(last).arg(dest);
}

// The pairwise search ScriptModel used before it indexed values. Views animate the row
// operations, so ScriptModel has to keep producing exactly these.
QStringList referenceUpdate(Values& values, const Values& newValues, const ValueEq& eq) {
	auto ops = QStringList();
	qsizetype pos = 0;
	qsizetype newPos = 0;

	auto findOld = [&](const QJSValue& value) {
		auto iter = std::find_if(values.begin() + pos, values.end(), [&](const QJSValue& v) {
			return eq(v, value);
		});
		return iter == values.end() ? -1 : std::distance(values.begin(), iter);
	};

	auto newContains = [&](const QJSValue& value) {
		return std::any_of(newValues.begin() + newPos, newValues.end(), [&](const QJSValue& v) {
			return eq(v, value);
		});
	};

	while (true) {
		if (newPos == newValues.length()) {
			if (pos == values.length()) return ops;
			ops << op("remove", pos, values.length() - 1);
			values.resize(pos);
			return ops;
		} else if (pos == values.length()) {
			ops << op("insert", pos, newValues.length() - 1);
			values.append(newValues.sliced(newPos));
			return ops;
		} else if (eq(newValues.at(newPos), values.at(pos))) {
			const auto first = pos;

			while (pos != values.length() && newPos != newValues.length()
			       && !newValues.at(newPos).strictlyEquals(values.at(pos))
			       && (pos != first || eq(newValues.at(newPos), values.at(pos))))
			{
				values[pos++] = newValues.at(newPos++);
			}

			if (pos != first) {
				ops << op("change", first, pos - 1);
			} else {
				pos++;
				newPos++;
			}
		} else if (auto oldPos = findOld(newValues.at(newPos)); oldPos == -1) {
			const auto first = newPos;
			do newPos++;
			while (newPos != newValues.length() && findOld(newValues.at(newPos)) == -1);

			const auto inserted = newValues.sliced(first, newPos - first);
			ops << op("insert", pos, pos + inserted.length() - 1);
			for (const auto& value: inserted) values.insert(pos++, value);
		} else if (!newContains(values.at(pos))) {
			auto end = pos;
			do end++;
			while (end != values.length() && !newContains(values.at(end)));

			ops << op("remove", pos, end - 1);
			values.remove(pos, end - pos);
		} else {
			const auto first = oldPos;
			do {
				oldPos++;
				newPos++;
			} while (oldPos != values.length() && newPos != newValues.length()
			         && eq(values.at(oldPos), newValues.at(newPos)));

			ops << op("move", first, oldPos - 1, pos);
			for (auto i = first; i != oldPos; i++) values.move(i, pos++);
		}
	}
}

// Records the row operations a view would see and applies them to its own copy of the rows.
class ViewRecorder: public QObject {
public:
	explicit ViewRecorder(ScriptModel* model): model(model), rows(model->values()) {
		QObject::connect(model, &ScriptModel::rowsInserted, this, [this](auto&, int first, int last) {
			this->ops << op("insert", first, last);
			for (auto i = first; i <= last; i++) this->rows.insert(i, this->model->values().at(i));
		});

		QObject::connect(model, &ScriptModel::rowsRemoved, this, [this](auto&, int first, int last) {
			this->ops << op("remove", first, last);
			this->rows.remove(first, last - first + 1);
		});

		QObject::connect(
		    model,
		    &ScriptModel::rowsMoved,
		    this,
		    [this](auto&, int first, int last, auto&, int dest) {
			    this->ops << op("move", first, last, dest);
			    for (auto i = first; i <= last; i++) this->rows.move(i, dest + i - first);
		    }
		);

		QObject::connect(model, &ScriptModel::dataChanged, this, [this](auto& first, auto& last) {
			this->ops << op("change", first.row(), last.row());
			for (auto i = first.row(); i <= last.row(); i++) this->rows[i] = this->model->values().at(i);
		});
	}

	ScriptModel* model;
	Values rows;
	QStringList ops;
};

bool isNaN(const QJSValue& value) { return value.isNumber() && qIsNaN(value.toNumber()); }

bool sameValues(const Values& a, const Values& b) {
	return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& a, const auto& b) {
		return a.strictlyEquals(b) || (isNaN(a) && isNaN(b));
	});
}

} // namespace

class ScriptModelTest: public QObject {
	Q_OBJECT;

private:
	static QJSValue wrap(QJSEngine& engine, QObject* object) {
		QJSEngine::setObjectOwnership(object, QJSEngine::CppOwnership);
		return engine.newQObject(object);
	}

	static Values entries(QJSEngine& engine, QObject* parent, int count, int firstKey = 0) {
		auto values = Values();
		for (auto i = 0; i != count; i++) values << wrap(engine, new Entry(firstKey + i, parent));
		return values;
	}

	static void shuffle(Values& values, QRandomGenerator& random) {
		std::shuffle(values.begin(), values.end(), random);
	}

private slots:
	void cleanup() {
		Entry::onRead = nullptr;
		Entry::reads = 0;
	}

	void matchesPairwiseSearch_data() {
		QTest::addColumn<QString>("kind");
		QTest::addColumn<QString>("objectProp");
		QTest::addColumn<bool>("structure");

		for (const auto* kind: {"object", "string", "number", "keyed", "record", "mixed"}) {
			for (const auto* objectProp: {"", "k"}) {
				for (auto structure: {false, true}) {
					QTest::addRow(
					    "%s-%s-%s",
					    kind,
					    *objectProp ? "key" : "value",
					    structure ? "structure" : "identity"
					) << kind
					  << objectProp << structure;
				}
			}
		}
	}

	void matchesPairwiseSearch() {
		QFETCH(QString, kind);
		QFETCH(QString, objectProp);
		QFETCH(bool, structure);

		QJSEngine engine;
		QObject parent;
		QRandomGenerator random(1234);

		// Updates between single rows never use the index, and only insert a row for unequal values.
		ScriptModel pair;
		pair.setObjectProp(objectProp);
		pair.setComparisonMode(structure ? ObjectComparison::Structure : ObjectComparison::Identity);
		auto pairEqual = false;
		connect(&pair, &ScriptModel::rowsInserted, this, [&] { pairEqual = false; });

		const ValueEq eq = [&](const QJSValue& a, const QJSValue& b) {
			if (a.strictlyEquals(b)) return true;
			pair.setValues({a});
			pairEqual = true;
			pair.setValues({b});
			return pairEqual;
		};

		// Equal keys are common for "keyed" and "mixed", and "mixed" has values with no key.
		auto pool = Values();
		const auto add = [&](const QString& script) {
			pool << engine.evaluate(script);
			QVERIFY2(!pool.last().isError(), qPrintable(pool.last().toString()));
		};

		for (auto i = 0; i != 80; i++) {
			if (kind == "object") pool << wrap(engine, new Entry(i, &parent));
			else if (kind == "string") add(QStringLiteral("'value %1'").arg(i));
			else if (kind == "number") add(QStringLiteral("%1 / 4").arg(i - 40));
			else if (kind == "keyed") add(QStringLiteral("({k: 'key %1', v: %2})").arg(i / 2).arg(i));
			else if (kind == "record") add(QStringLiteral("({v: %1, w: 'x'})").arg(i / 2));
		}

		if (kind == "mixed") {
			for (auto i = 0; i != 10; i++) {
				pool << wrap(engine, new Entry(i, &parent));
				add(QString::number(i));
				add(QStringLiteral("'%1'").arg(i));
				add(QStringLiteral("({k: %1})").arg(i));
				add(QStringLiteral("({k: '%1', v: 1})").arg(i));
				add(QStringLiteral("({v: %1})").arg(i));
			}

			for (auto i = 0; i != 3; i++) {
				auto* destroyed = new Entry(i, nullptr);
				pool << wrap(engine, destroyed);
				delete destroyed;
			}

			for (const auto* script:
			     {"null",
			      "undefined",
			      "NaN",
			      "-0",
			      "true",
			      "false",
			      "''",
			      "[]",
			      "[1]",
			      "({})",
			      "({k: NaN})",
			      "({k: null})",
			      "({k: undefined})",
			      "({k: ({})})",
			      "new Date(0)",
			      "() => 1",
			      "Symbol.iterator",
			      "Infinity"})
			{
				add(script);
			}
		}

		ScriptModel model;
		model.setObjectProp(objectProp);
		model.setComparisonMode(structure ? ObjectComparison::Structure : ObjectComparison::Identity);
		QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
		ViewRecorder view(&model);
		QSignalSpy valuesChanged(&model, &ScriptModel::valuesChanged);
		auto expected = Values();

		for (auto round = 0; round != 150; round++) {
			auto next = expected;

			switch (random.bounded(6)) {
			case 0: shuffle(next, random); break;
			case 1: std::reverse(next.begin(), next.end()); break;
			case 2: next.removeIf([&](const QJSValue&) { return random.bounded(3) == 0; }); break;
			case 3:
				next = pool;
				shuffle(next, random);
				next.resize(random.bounded(static_cast<int>(pool.length()) + 1));
				break;
			case 4:
				// Duplicates are unsupported, but have to stay harmless.
				for (auto i = random.bounded(4); i >= 0; i--) {
					next.insert(
					    random.bounded(static_cast<int>(next.length()) + 1),
					    pool.at(random.bounded(static_cast<int>(pool.length())))
					);
				}
				break;
			case 5:
				for (auto i = random.bounded(4); i >= 0 && !next.isEmpty(); i--) {
					const auto length = static_cast<int>(next.length());
					next.move(random.bounded(length), random.bounded(length));
					next[random.bounded(length)] = pool.at(random.bounded(static_cast<int>(pool.length())));
				}
				break;
			}

			view.ops.clear();
			valuesChanged.clear();
			const auto ops = referenceUpdate(expected, next, eq);
			model.setValues(next);

			QCOMPARE(view.ops, ops);
			QCOMPARE(valuesChanged.count(), ops.isEmpty() ? 0 : 1);
			QVERIFY(sameValues(model.values(), expected));
			QVERIFY(sameValues(view.rows, expected));
		}
	}

	void comparisonsScaleLinearly_data() {
		QTest::addColumn<QString>("change");
		for (const auto* change: {"shuffle", "reverse", "replace", "filter", "restore"}) {
			QTest::newRow(change) << change;
		}
	}

	// A pairwise search reads these keys hundreds of thousands of times.
	void comparisonsScaleLinearly() {
		QFETCH(QString, change);
		constexpr auto COUNT = 1000;

		QJSEngine engine;
		QObject parent;
		QRandomGenerator random(1);

		auto before = entries(engine, &parent, COUNT);
		auto after = before;

		if (change == "shuffle") shuffle(after, random);
		else if (change == "reverse") std::reverse(after.begin(), after.end());
		else if (change == "replace") after = entries(engine, &parent, COUNT, COUNT);
		else {
			shuffle(after, random);
			after.resize(COUNT / 2);
			if (change == "restore") std::swap(before, after);
		}

		ScriptModel model;
		model.setObjectProp("k");
		model.setValues(before);
		Entry::reads = 0;
		model.setValues(after);

		QVERIFY(sameValues(model.values(), after));
		QVERIFY2(Entry::reads <= 20 * COUNT, qPrintable(QString::number(Entry::reads)));
	}

	void survivesValuesDestroyedByViews() {
		QJSEngine engine;
		QObject parent;
		QRandomGenerator random(5);

		for (auto round = 0; round != 50; round++) {
			auto before = entries(engine, &parent, 60);
			auto after = before + entries(engine, &parent, 20, 60);
			shuffle(after, random);
			after.resize(50);

			ScriptModel model;
			if (round % 2) model.setObjectProp("k");
			model.setValues(before);
			QAbstractItemModelTester tester(
			    &model,
			    QAbstractItemModelTester::FailureReportingMode::QtTest
			);

			const auto destroySome = [&] {
				for (auto i = 0; i != 3; i++) {
					delete before.at(random.bounded(60)).toQObject();
					delete after.at(random.bounded(50)).toQObject();
				}
			};

			connect(&model, &ScriptModel::rowsInserted, this, destroySome);
			connect(&model, &ScriptModel::rowsMoved, this, destroySome);
			connect(&model, &ScriptModel::rowsAboutToBeRemoved, this, destroySome);
			model.setValues(after);
			QVERIFY(sameValues(model.values(), after));
		}
	}

	void appliesValuesSetDuringUpdate_data() {
		QTest::addColumn<bool>("fromKey");
		QTest::newRow("from-view") << false;
		QTest::newRow("from-key-getter") << true;
	}

	void appliesValuesSetDuringUpdate() {
		QFETCH(bool, fromKey);

		QJSEngine engine;
		QObject parent;
		QRandomGenerator random(9);
		const auto before = entries(engine, &parent, 100);

		// Interrupts pairwise comparisons, indexing and row operations.
		for (auto interruptAt = 0; interruptAt < 600; interruptAt += 7) {
			auto middle = before;
			auto after = before;
			shuffle(middle, random);
			shuffle(after, random);
			after.resize(70);

			ScriptModel model;
			model.setObjectProp("k");
			model.setValues(before);
			QAbstractItemModelTester tester(
			    &model,
			    QAbstractItemModelTester::FailureReportingMode::QtTest
			);
			ViewRecorder view(&model);

			auto countdown = fromKey ? interruptAt : interruptAt / 10;
			auto interrupted = false;
			const auto interrupt = [&] {
				if (countdown-- != 0) return;
				interrupted = true;
				model.setValues(after);
				QCOMPARE(model.values().length(), model.rowCount(QModelIndex()));
			};

			if (fromKey) Entry::onRead = interrupt;
			else connect(&model, &ScriptModel::rowsMoved, this, interrupt);
			model.setValues(middle);
			Entry::onRead = nullptr;

			QVERIFY(interrupted);
			QVERIFY(sameValues(model.values(), after));
			QVERIFY(sameValues(view.rows, after));
		}
	}
};

QTEST_GUILESS_MAIN(ScriptModelTest)

#include "scriptmodel_test.moc"

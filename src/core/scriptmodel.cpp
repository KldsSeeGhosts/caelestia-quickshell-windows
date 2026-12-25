#include "scriptmodel.hpp"
#include <algorithm>
#include <iterator>
#include <optional>

#include <qabstractitemmodel.h>
#include <qcontainerfwd.h>
#include <qhash.h>
#include <qjsvalue.h>
#include <qjsvalueiterator.h>
#include <qlist.h>
#include <qnamespace.h>
#include <qnumeric.h>
#include <qobject.h>
#include <qtmetamacros.h>
#include <qtversionchecks.h>
#include <qtypes.h>
#include <qvariant.h>

namespace {
struct RecursionPair {
	const QJSValue* a;
	const QJSValue* b;
	const RecursionPair* previous;
};

bool qjsValueStructuralEq(
    const QJSValue& a,
    const QJSValue& b,
    const RecursionPair* activePair = nullptr
) {
	if (a.strictlyEquals(b)) return true;

	const auto jsValueType = QMetaType::fromType<QJSValue>();
	const auto aIsNative = a.toVariant(QJSValue::RetainJSObjects).metaType() != jsValueType;
	const auto bIsNative = b.toVariant(QJSValue::RetainJSObjects).metaType() != jsValueType;
	if (aIsNative || bIsNative) return false;

	if (!a.isObject() || !b.isObject() || a.isCallable() || b.isCallable()) return false;
	if (a.isArray() != b.isArray()) return false;

	for (const auto* pair = activePair; pair != nullptr; pair = pair->previous) {
		if (a.strictlyEquals(*pair->a) || b.strictlyEquals(*pair->b)) return false;
	}

	const auto nextActivePair = RecursionPair {.a = &a, .b = &b, .previous = activePair};

	auto aIter = QJSValueIterator(a);
	auto bIter = QJSValueIterator(b);

	while (aIter.hasNext()) {
		if (!bIter.hasNext()) return false;

		aIter.next();
		bIter.next();

		const auto aName = aIter.name();
		const auto bName = bIter.name();
		const auto aValue = aIter.value();

		if (aName == bName) {
			const auto bValue = bIter.value();
			if (!qjsValueStructuralEq(aValue, bValue, &nextActivePair)) return false;
		} else {
			if (!b.hasOwnProperty(aName)) return false;

			const auto bValue = b.property(aName);
			if (!qjsValueStructuralEq(aValue, bValue, &nextActivePair)) return false;
		}
	}

	return !bIter.hasNext();
}

// Gives equal values equal ids, so they can be searched for without comparing each pair of values.
class ValueIndex {
public:
	// Indexes both lists from the given positions onward. Returns nullopt if any value can only be
	// compared pairwise.
	template <typename KeyOf>
	static std::optional<ValueIndex> create(
	    const QList<QJSValue>& oldValues,
	    qsizetype oldStart,
	    const QList<QJSValue>& newValues,
	    qsizetype newStart,
	    const KeyOf& keyOf
	) {
		auto index = ValueIndex();

		if (!index.addValues(index.oldIds, oldValues, oldStart, keyOf)) return std::nullopt;
		index.oldIdCount = index.idCount;
		if (!index.addValues(index.newIds, newValues, newStart, keyOf)) return std::nullopt;

		index.lastNewPositions.resize(index.idCount, -1);
		for (auto i = newStart; i != newValues.length(); i++) {
			index.lastNewPositions[index.newIds.at(i)] = i;
		}

		return index;
	}

	[[nodiscard]] bool matches(qsizetype oldPos, qsizetype newPos) const {
		return this->oldIds.at(oldPos) == this->newIds.at(newPos);
	}

	// Returns the first position of the new value in the old list, or -1.
	[[nodiscard]] qsizetype findOld(qsizetype newPos, qsizetype oldStart) const {
		const auto id = this->newIds.at(newPos);
		if (id >= this->oldIdCount) return -1;
		return this->oldIds.indexOf(id, oldStart);
	}

	[[nodiscard]] bool newContains(qsizetype oldPos, qsizetype newStart) const {
		return this->lastNewPositions.at(this->oldIds.at(oldPos)) >= newStart;
	}

	// These mirror changes to the old list. Inserted values are never searched for.
	void insert(qsizetype pos, qsizetype count) { this->oldIds.insert(pos, count, -1); }
	void remove(qsizetype pos, qsizetype count) { this->oldIds.remove(pos, count); }

	void move(qsizetype start, qsizetype end, qsizetype dest) {
		const auto begin = this->oldIds.begin();
		std::rotate(begin + dest, begin + start, begin + end);
	}

private:
	template <typename KeyOf>
	bool addValues(
	    QList<qsizetype>& ids,
	    const QList<QJSValue>& values,
	    qsizetype start,
	    const KeyOf& keyOf
	) {
		ids.resize(values.length(), -1);

		for (auto i = start; i != values.length(); i++) {
			const auto id = this->idFor(keyOf(values.at(i)));
			if (id == -1) return false;
			ids[i] = id;
		}

		return true;
	}

	// Must agree with QJSValue::strictlyEquals.
	qsizetype idFor(const QJSValue& key) {
		// Wrappers of destroyed objects hold a null pointer and are equal to each other.
		if (key.isQObject()) return this->idIn(this->objects, key.toQObject());
		if (key.isString()) return this->idIn(this->strings, key.toString());

		if (key.isNumber()) {
			const auto number = key.toNumber();
			// NaN isn't equal to itself.
			if (!qIsNaN(number)) return this->idIn(this->numbers, number);
		}

		return -1;
	}

	template <typename T>
	qsizetype idIn(QHash<T, qsizetype>& ids, const T& key) {
		const auto id = ids.tryEmplace(key, this->idCount);
		if (id.inserted) this->idCount++;
		return *id.iterator;
	}

	QHash<QObject*, qsizetype> objects;
	QHash<QString, qsizetype> strings;
	QHash<double, qsizetype> numbers;
	qsizetype idCount = 0;
	// Ids from here on only appear in the new list.
	qsizetype oldIdCount = 0;
	QList<qsizetype> oldIds;
	QList<qsizetype> newIds;
	QList<qsizetype> lastNewPositions;
};
} // namespace

bool ScriptModel::updateValuesUnique(const QList<QJSValue>& newValues) {
	auto anyChanges = false;

	this->isModifying = true;
	this->mValues.reserve(newValues.size());

	auto iter = this->mValues.begin();
	auto newIter = newValues.begin();

	auto comparisonValue = [this](const QJSValue& value) {
		if (value.hasProperty(this->cmpKey)) return value.property(this->cmpKey);

		return value;
	};

	auto valueCmp = [&, this](const QJSValue& a, const QJSValue& b) {
		if (a.strictlyEquals(b)) return true;

		const auto aValue = this->cmpKey.isEmpty() ? a : comparisonValue(a);
		const auto bValue = this->cmpKey.isEmpty() ? b : comparisonValue(b);

		if (this->mComparisonMode == ObjectComparison::Identity) {
			return aValue.strictlyEquals(bValue);
		} else {
			return qjsValueStructuralEq(aValue, bValue);
		}
	};

	auto eqPredicate = [&](const QJSValue& b) {
		return [&](const QJSValue& a) { return valueCmp(a, b); };
	};

	auto valueIndex = std::optional<ValueIndex>();
	auto canIndex = true;
	qsizetype comparisons = 0;

	auto oldPos = [&, this](auto pos) { return std::distance(this->mValues.begin(), pos); };
	auto newPos = [&](auto pos) { return std::distance(newValues.begin(), pos); };

	// Most updates are small or simple, so only index the remaining values once searching for them
	// has cost about as much as indexing them would. Creating the index costs about 16 comparisons.
	auto useIndex = [&, this]() {
		if (valueIndex || !canIndex) return canIndex;

		const auto remaining =
		    std::distance(iter, this->mValues.end()) + std::distance(newIter, newValues.end());
		if (comparisons <= remaining + 16) return false;

		valueIndex = ValueIndex::create(
		    this->mValues,
		    oldPos(iter),
		    newValues,
		    newPos(newIter),
		    [&, this](const QJSValue& value) {
			    return this->cmpKey.isEmpty() ? value : comparisonValue(value);
		    }
		);

		canIndex = valueIndex.has_value();
		return canIndex;
	};

	auto matches = [&](auto oldValue, auto newValue) {
		if (valueIndex) return valueIndex->matches(oldPos(oldValue), newPos(newValue));
		return valueCmp(*newValue, *oldValue);
	};

	// Finds *newIter in the remaining old values.
	auto findOld = [&, this]() {
		if (useIndex()) {
			const auto pos = valueIndex->findOld(newPos(newIter), oldPos(iter));
			return pos == -1 ? this->mValues.end() : this->mValues.begin() + pos;
		}

		auto found = std::find_if(iter, this->mValues.end(), eqPredicate(*newIter));
		comparisons += std::distance(iter, found) + 1;
		return found;
	};

	// Checks for *iter in the remaining new values.
	auto newContainsOld = [&]() {
		if (useIndex()) return valueIndex->newContains(oldPos(iter), newPos(newIter));

		auto found = std::find_if(newIter, newValues.end(), eqPredicate(*iter));
		comparisons += std::distance(newIter, found) + 1;
		return found != newValues.end();
	};

	while (true) {
		if (newIter == newValues.end()) {
			if (iter == this->mValues.end()) break;

			auto startIndex = static_cast<qint32>(newValues.length());
			auto endIndex = static_cast<qint32>(this->mValues.length() - 1);

			this->beginRemoveRows(QModelIndex(), startIndex, endIndex);
			this->mValues.erase(iter, this->mValues.end());
			this->endRemoveRows();
			anyChanges = true;

			break;
		} else if (iter == this->mValues.end()) {
			// Prior branch ensures length is at least 1.
			auto startIndex = static_cast<qint32>(this->mValues.length());
			auto endIndex = static_cast<qint32>(newValues.length() - 1);

			this->beginInsertRows(QModelIndex(), startIndex, endIndex);
			this->mValues.append(newValues.sliced(startIndex));
			this->endInsertRows();
			anyChanges = true;

			break;
		} else if (newIter->strictlyEquals(*iter)) {
			++iter;
			++newIter;
		} else if (!matches(iter, newIter)) {
			auto oldIter = findOld();

			if (oldIter != this->mValues.end()) {
				if (!newContainsOld()) {
					// Remove any entries we would otherwise move around that aren't in the new list.
					auto startIter = iter;

					do {
						++iter;
					} while (iter != this->mValues.end() && !newContainsOld());

					auto index = static_cast<qint32>(std::distance(this->mValues.begin(), iter));
					auto startIndex = static_cast<qint32>(std::distance(this->mValues.begin(), startIter));

					this->beginRemoveRows(QModelIndex(), startIndex, index - 1);
					iter = this->mValues.erase(startIter, iter);
					if (valueIndex) valueIndex->remove(startIndex, index - startIndex);
					this->endRemoveRows();
					anyChanges = true;
				} else {
					// Advance iters to capture a whole move sequence as a single operation if possible.
					auto oldStartIter = oldIter;
					do {
						++oldIter;
						++newIter;
					} while (oldIter != this->mValues.end() && newIter != newValues.end()
					         && matches(oldIter, newIter));

					auto index = static_cast<qint32>(std::distance(this->mValues.begin(), iter));
					auto oldStartIndex =
					    static_cast<qint32>(std::distance(this->mValues.begin(), oldStartIter));
					auto oldIndex = static_cast<qint32>(std::distance(this->mValues.begin(), oldIter));
					auto len = oldIndex - oldStartIndex;

					this->beginMoveRows(QModelIndex(), oldStartIndex, oldIndex - 1, QModelIndex(), index);

					auto begin = this->mValues.begin();
					std::rotate(begin + index, begin + oldStartIndex, begin + oldIndex);
					if (valueIndex) valueIndex->move(oldStartIndex, oldIndex, index);

					iter = this->mValues.begin() + (index + len);
					this->endMoveRows();
					anyChanges = true;
				}
			} else {
				auto startNewIter = newIter;

				do {
					newIter++;
				} while (newIter != newValues.end() && findOld() == this->mValues.end());

				auto index = static_cast<qint32>(std::distance(this->mValues.begin(), iter));
				auto newIndex = static_cast<qint32>(std::distance(newValues.begin(), newIter));
				auto startNewIndex = static_cast<qint32>(std::distance(newValues.begin(), startNewIter));
				auto len = newIndex - startNewIndex;

				this->beginInsertRows(QModelIndex(), index, index + len - 1);
#if QT_VERSION <= QT_VERSION_CHECK(6, 8, 0)
				this->mValues.resize(this->mValues.length() + len);
#else
				this->mValues.resizeForOverwrite(this->mValues.length() + len);
#endif
				iter = this->mValues.begin() + index; // invalidated
				std::move_backward(iter, this->mValues.end() - len, this->mValues.end());
				iter = std::copy(startNewIter, newIter, iter);
				if (valueIndex) valueIndex->insert(index, len);
				this->endInsertRows();
				anyChanges = true;
			}
		} else {
			auto first = static_cast<qint32>(std::distance(this->mValues.begin(), iter));
			auto index = first;

			do {
				this->mValues.replace(index, *newIter);
				++iter;
				++newIter;
				++index;
			} while (iter != this->mValues.end() && newIter != newValues.end()
			         && !newIter->strictlyEquals(*iter));

			this->dataChanged(
			    this->index(first, 0, QModelIndex()),
			    this->index(index - 1, 0, QModelIndex()),
			    {Qt::UserRole}
			);

			anyChanges = true;
		}
	}

	this->isModifying = false;

	if (this->stagedValues.has_value()) {
		auto values = *this->stagedValues;
		this->stagedValues.reset();
		anyChanges |= this->updateValuesUnique(values);
	}

	return anyChanges;
}

void ScriptModel::setValues(const QList<QJSValue>& newValues) {
	// Re-entrant modification waits for the original modification to complete to avoid mishandled duplicates.
	if (this->isModifying) {
		this->stagedValues = newValues;
		return;
	}

	auto changed = this->updateValuesUnique(newValues);
	if (changed) emit this->valuesChanged();
}

void ScriptModel::setObjectProp(const QString& objectProp) {
	if (objectProp == this->cmpKey) return;
	this->cmpKey = objectProp;
	this->updateValuesUnique(this->mValues);
	emit this->objectPropChanged();
}

void ScriptModel::setComparisonMode(ObjectComparison::Enum comparisonMode) {
	if (comparisonMode == this->mComparisonMode) return;
	this->mComparisonMode = comparisonMode;
	emit this->comparisonModeChanged();
}

qint32 ScriptModel::rowCount(const QModelIndex& parent) const {
	if (parent != QModelIndex()) return 0;
	return static_cast<qint32>(this->mValues.length());
}

QVariant ScriptModel::data(const QModelIndex& index, qint32 role) const {
	if (role != Qt::UserRole) return QVariant();
	return this->mValues.at(index.row()).toVariant(QJSValue::RetainJSObjects);
}

QHash<int, QByteArray> ScriptModel::roleNames() const { return {{Qt::UserRole, "modelData"}}; }

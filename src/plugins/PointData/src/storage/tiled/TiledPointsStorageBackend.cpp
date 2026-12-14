// SPDX-License-Identifier: LGPL-3.0-or-later
// A corresponding LICENSE file is located in the root directory of this source tree
// Copyright (C) 2023 BioVault (Biomedical Visual Analytics Unit LUMC - TU Delft)

#include "TiledPointsStorageBackend.h"

#include "../dense/DenseStorageBackendConversionAction.h"
#include "../interface/StorageBackendConversionAction.h"
#include "../sparse/SparseStorageBackendConversionAction.h"
#include "TiledStorageBackendConversionAction.h"
#include "PointDataTiledSerialization.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <QFutureSynchronizer>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <workflow/WorkflowPlan.h>
#include <workflow/WorkflowExecutionContext.h>

namespace mv::pointdata::storage
{

namespace
{

using TileCoordinate = std::pair<std::uint64_t, std::uint64_t>;

constexpr std::size_t maxConcurrentTileLoads = 8;
constexpr std::size_t maxTilesPerLoadBatch = maxConcurrentTileLoads;

class FetchTiming
{
public:
    FetchTiming(const char* operation, const std::uint64_t rows, const std::uint64_t columns, const bool rangeLoader, const mv::pointdata::tiled::PointDataTiledStorage& storage) :
        _operation(operation),
        _rows(rows),
        _columns(columns),
        _rangeLoader(rangeLoader),
        _storage(rangeLoader ? nullptr : &storage),
        _initialCacheHits(_storage ? _storage->cacheHits() : 0),
        _initialCacheMisses(_storage ? _storage->cacheMisses() : 0),
        _started(std::chrono::steady_clock::now())
    {
    }

    ~FetchTiming() = default;

    template<typename Loader>
    auto loadRange(Loader&& loader)
    {
        const auto start = std::chrono::steady_clock::now();
        auto result = std::forward<Loader>(loader)();
        _rangeLoadNanoseconds += elapsedNanoseconds(start);
        ++_rangeLoadCalls;
        return result;
    }

    template<typename Visitor>
    void visit(Visitor&& visitor, const PointDataAccessView& view)
    {
        const auto start = std::chrono::steady_clock::now();
        std::forward<Visitor>(visitor)(view);
        _visitorNanoseconds += elapsedNanoseconds(start);
        ++_visitorCalls;
    }

    void tileBatch(const std::chrono::steady_clock::time_point start, const std::size_t tileCount)
    {
        _tileAcquireNanoseconds += elapsedNanoseconds(start);
        ++_tileBatches;
        _tilesRequested += tileCount;
    }

private:
    static std::uint64_t elapsedNanoseconds(const std::chrono::steady_clock::time_point start)
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }

    const char* _operation;
    std::uint64_t _rows;
    std::uint64_t _columns;
    bool _rangeLoader;
    const mv::pointdata::tiled::PointDataTiledStorage* _storage;
    std::uint64_t _initialCacheHits;
    std::uint64_t _initialCacheMisses;
    std::chrono::steady_clock::time_point _started;
    std::uint64_t _rangeLoadNanoseconds = 0;
    std::uint64_t _tileAcquireNanoseconds = 0;
    std::uint64_t _visitorNanoseconds = 0;
    std::uint64_t _rangeLoadCalls = 0;
    std::uint64_t _tileBatches = 0;
    std::uint64_t _tilesRequested = 0;
    std::uint64_t _visitorCalls = 0;
};

QThreadPool& tileLoadThreadPool()
{
    static QThreadPool pool;
    static const auto configured = []() {
        pool.setMaxThreadCount(static_cast<int>(maxConcurrentTileLoads));
        pool.setExpiryTimeout(-1);
        return true;
    }();
    static_cast<void>(configured);
    return pool;
}

std::vector<mv::pointdata::tiled::TileView> acquireTiles(const mv::pointdata::tiled::PointDataTiledStorage& storage, const std::vector<TileCoordinate>& coordinates, FetchTiming* timing = nullptr)
{
    std::vector<mv::pointdata::tiled::TileView> tiles(coordinates.size());
    if (coordinates.size() == 1)
    {
        const auto start = std::chrono::steady_clock::now();
        tiles.front() = storage.acquire(coordinates.front().first, coordinates.front().second);
        if (timing)
            timing->tileBatch(start, coordinates.size());
        return tiles;
    }

    const auto start = std::chrono::steady_clock::now();
    std::exception_ptr failure;
    std::mutex failureMutex;
    QFutureSynchronizer<void> futures;

    for (std::size_t index = 0; index < coordinates.size(); ++index)
    {
        futures.addFuture(QtConcurrent::run(&tileLoadThreadPool(), [&storage, &coordinates, &tiles, &failure, &failureMutex, index]() {
            try
            {
                tiles[index] = storage.acquire(coordinates[index].first, coordinates[index].second);
            }
            catch (...)
            {
                std::lock_guard lock(failureMutex);
                if (!failure)
                    failure = std::current_exception();
            }
        }));
    }

    futures.waitForFinished();

    if (failure)
        std::rethrow_exception(failure);

    if (timing)
        timing->tileBatch(start, coordinates.size());

    return tiles;
}

PointDataAccessView makeTileAccessView(const mv::pointdata::tiled::TileView& tile, const std::uint64_t rowOffset, const std::uint64_t columnOffset, const std::uint64_t rows, const std::uint64_t columns, const std::uint32_t typeIndex)
{
    PointDataAccessView view;
    view.data = static_cast<const char*>(tile.data())
        + rowOffset * tile.columns() * tile.elementSize()
        + columnOffset * tile.elementSize();
    view.rows             = rows;
    view.columns          = columns;
    view.rowStrideBytes   = tile.columns() * tile.elementSize();
    view.elementTypeIndex = typeIndex;
    view.elementSizeBytes = static_cast<std::uint32_t>(tile.elementSize());
    view.lifetime         = tile.lifetimeToken();
    return view;
}

PointDataAccessView makeOwnedRangeView(const std::shared_ptr<QByteArray>& bytes, const std::uint64_t rows, const std::uint64_t columns, const std::size_t elementSize, const std::uint32_t typeIndex)
{
    PointDataAccessView view;
    view.data = bytes->constData();
    view.rows = rows;
    view.columns = columns;
    view.rowStrideBytes = columns * elementSize;
    view.elementTypeIndex = typeIndex;
    view.elementSizeBytes = static_cast<std::uint32_t>(elementSize);
    view.lifetime = std::shared_ptr<const void>(bytes, bytes->constData());
    return view;
}

std::shared_ptr<QByteArray> loadRangeBytes(const TiledPointsStorageBackend::RangeLoader& loader, const std::uint64_t firstRow, const std::uint64_t rowCount, const std::uint64_t firstColumn, const std::uint64_t columnCount, const std::size_t elementSize)
{
    if (elementSize == 0 || (columnCount != 0 && rowCount > static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max()) / columnCount / elementSize))
        throw std::overflow_error("Strip-backed point-data range exceeds the supported size");

    const auto expectedSize = rowCount * columnCount * elementSize;
    auto bytes = std::make_shared<QByteArray>(loader(firstRow, rowCount, firstColumn, columnCount));
    if (bytes->size() != static_cast<qsizetype>(expectedSize))
        throw std::runtime_error("Strip-backed point-data range has an unexpected size");
    return bytes;
}

struct AxisSegment
{
    std::uint64_t outputOffset = 0;
    std::uint64_t count = 0;
    std::uint64_t sourceOffset = 0;
    bool inserted = false;
};

void validateMatrixExtent(const std::uint64_t rows, const std::uint64_t columns, const std::size_t elementSize)
{
    if (rows != 0 && columns > std::numeric_limits<std::uint64_t>::max() / rows)
        throw std::overflow_error("Point-data matrix dimensions exceed the supported element count");

    const auto elementCount = rows * columns;
    if (elementSize != 0 && elementCount > std::numeric_limits<std::uint64_t>::max() / elementSize)
        throw std::overflow_error("Point-data matrix exceeds the supported byte size");
}

std::vector<AxisSegment> makeAxisSegments(const std::uint64_t outputOffset, const std::uint64_t count, const std::uint64_t position, const std::uint64_t editCount, const bool inserting, const bool editedAxis)
{
    if (!editedAxis)
        return { { outputOffset, count, outputOffset, false } };

    std::vector<AxisSegment> segments;
    const auto outputEnd = outputOffset + count;
    auto cursor = outputOffset;

    while (cursor < outputEnd)
    {
        const auto insertedEnd = position + editCount;
        const auto isInserted = inserting && cursor >= position && cursor < insertedEnd;
        std::uint64_t segmentEnd = outputEnd;
        std::uint64_t sourceOffset = cursor;

        if (isInserted)
        {
            segmentEnd = std::min(outputEnd, insertedEnd);
            sourceOffset = cursor - position;
        }
        else if (cursor < position)
        {
            segmentEnd = std::min(outputEnd, position);
        }
        else if (inserting)
        {
            sourceOffset = cursor - editCount;
        }
        else
        {
            sourceOffset = cursor + editCount;
        }

        segments.push_back({ cursor - outputOffset, segmentEnd - cursor, sourceOffset, isInserted });
        cursor = segmentEnd;
    }

    return segments;
}

void copyStorageRange(const std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage>& storage, const TiledPointsStorageBackend::RangeLoader& rangeLoader, const std::uint64_t sourceRow, const std::uint64_t rowCount, const std::uint64_t sourceColumn, const std::uint64_t columnCount, QByteArray& destination, const std::uint64_t destinationColumns, const std::uint64_t destinationRow, const std::uint64_t destinationColumn)
{
    if (rowCount == 0 || columnCount == 0)
        return;

    const auto elementSize = storage->elementSize();
    const auto destinationRowBytes = destinationColumns * elementSize;

    if (rangeLoader)
    {
        const auto bytes = loadRangeBytes(rangeLoader, sourceRow, rowCount, sourceColumn, columnCount, elementSize);
        const auto sourceRowBytes = columnCount * elementSize;
        for (std::uint64_t row = 0; row < rowCount; ++row)
        {
            const auto destinationOffset = (destinationRow + row) * destinationRowBytes + destinationColumn * elementSize;
            std::memcpy(destination.data() + destinationOffset, bytes->constData() + row * sourceRowBytes, static_cast<std::size_t>(sourceRowBytes));
        }
        return;
    }

    const auto sourceRowEnd = sourceRow + rowCount;
    const auto sourceColumnEnd = sourceColumn + columnCount;
    auto currentRow = sourceRow;

    while (currentRow < sourceRowEnd)
    {
        const auto tileRow = currentRow / storage->rowTileSize();
        const auto tile = storage->acquire(tileRow, sourceColumn / storage->columnTileSize());
        if (!tile)
            throw std::runtime_error("Unable to load tiled point-data payload for structural mutation");

        const auto rowsInTile = std::min(sourceRowEnd - currentRow, tile.rowOffset() + tile.rows() - currentRow);
        auto currentColumn = sourceColumn;

        while (currentColumn < sourceColumnEnd)
        {
            const auto sourceTile = currentColumn / storage->columnTileSize() == tile.columnOffset() / storage->columnTileSize()
                ? tile
                : storage->acquire(tileRow, currentColumn / storage->columnTileSize());
            if (!sourceTile)
                throw std::runtime_error("Unable to load tiled point-data payload for structural mutation");

            const auto columnsInTile = std::min(sourceColumnEnd - currentColumn, sourceTile.columnOffset() + sourceTile.columns() - currentColumn);
            for (std::uint64_t row = 0; row < rowsInTile; ++row)
            {
                const auto sourceOffset = ((currentRow + row - sourceTile.rowOffset()) * sourceTile.columns() + currentColumn - sourceTile.columnOffset()) * elementSize;
                const auto destinationOffset = (destinationRow + currentRow - sourceRow + row) * destinationRowBytes + (destinationColumn + currentColumn - sourceColumn) * elementSize;
                std::memcpy(destination.data() + destinationOffset, static_cast<const char*>(sourceTile.data()) + sourceOffset, static_cast<std::size_t>(columnsInTile * elementSize));
            }

            currentColumn += columnsInTile;
        }

        currentRow += rowsInTile;
    }
}

QByteArray copyMutationInput(const PointDataAccessView& values, const std::uint32_t elementTypeIndex, const std::size_t elementSize)
{
    if (values.elementTypeIndex != elementTypeIndex || values.elementSizeBytes != elementSize)
        throw std::invalid_argument("Point-data mutation view element type does not match the stored data");
    if (elementSize == 0 || (values.columns != 0 && values.columns > std::numeric_limits<std::uint64_t>::max() / elementSize))
        throw std::overflow_error("Point-data mutation view row is too large");

    const auto rowBytes = values.columns * elementSize;
    if ((values.rows != 0 && values.rowStrideBytes < rowBytes) || (values.rows != 0 && values.columns != 0 && values.data == nullptr))
        throw std::invalid_argument("Point-data mutation view has an invalid layout");
    if (values.rows != 0 && rowBytes > static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max()) / values.rows)
        throw std::overflow_error("Point-data mutation view exceeds the supported size");

    QByteArray copy(static_cast<qsizetype>(values.rows * rowBytes), Qt::Uninitialized);
    for (std::uint64_t row = 0; row < values.rows; ++row)
        std::memcpy(copy.data() + row * rowBytes, values.rowData(row), static_cast<std::size_t>(rowBytes));
    return copy;
}

std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage> createEditedStorage(const std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage>& sourceStorage, const TiledPointsStorageBackend::RangeLoader& rangeLoader, const bool editPoints, const bool inserting, const std::uint64_t position, const std::uint64_t count, QByteArray insertedData)
{
    if (!sourceStorage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");

    const auto sourceRows = sourceStorage->rows();
    const auto sourceColumns = sourceStorage->columns();
    const auto resultRows = editPoints ? (inserting ? sourceRows + count : sourceRows - count) : sourceRows;
    const auto resultColumns = editPoints ? sourceColumns : (inserting ? sourceColumns + count : sourceColumns - count);
    const auto elementSize = sourceStorage->elementSize();
    validateMatrixExtent(resultRows, resultColumns, elementSize);
    const auto tileRows = resultRows / sourceStorage->rowTileSize() + (resultRows % sourceStorage->rowTileSize() != 0);
    const auto tileColumns = resultColumns / sourceStorage->columnTileSize() + (resultColumns % sourceStorage->columnTileSize() != 0);
    if (tileColumns != 0 && tileRows > std::numeric_limits<std::size_t>::max() / tileColumns)
        throw std::overflow_error("Point-data tile index exceeds the process address space");

    const auto generator = [sourceStorage, rangeLoader, editPoints, inserting, position, count, insertedData = std::move(insertedData), sourceColumns, elementSize](const mv::pointdata::tiled::TileDescriptor& descriptor) {
        if (descriptor.rows != 0 && descriptor.columns > std::numeric_limits<std::size_t>::max() / descriptor.rows / elementSize)
            throw std::overflow_error("Generated point-data tile exceeds the process address space");
        const auto tileBytes = descriptor.rows * descriptor.columns * elementSize;
        if (tileBytes > static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max()))
            throw std::overflow_error("Generated point-data tile exceeds the supported size");

        QByteArray payload(static_cast<qsizetype>(tileBytes), Qt::Uninitialized);
        const auto rowSegments = makeAxisSegments(descriptor.rowOffset, descriptor.rows, position, count, inserting, editPoints);
        const auto columnSegments = makeAxisSegments(descriptor.columnOffset, descriptor.columns, position, count, inserting, !editPoints);

        for (const auto& rowSegment : rowSegments)
        {
            for (const auto& columnSegment : columnSegments)
            {
                if (rowSegment.inserted || columnSegment.inserted)
                {
                    const auto inputColumns = editPoints ? sourceColumns : count;
                    for (std::uint64_t row = 0; row < rowSegment.count; ++row)
                    {
                        const auto sourceInputRow = rowSegment.sourceOffset + row;
                        const auto sourceInputColumn = columnSegment.sourceOffset;
                        const auto destinationOffset = ((rowSegment.outputOffset + row) * descriptor.columns + columnSegment.outputOffset) * elementSize;
                        const auto sourceOffset = (sourceInputRow * inputColumns + sourceInputColumn) * elementSize;
                        std::memcpy(payload.data() + destinationOffset, insertedData.constData() + sourceOffset, static_cast<std::size_t>(columnSegment.count * elementSize));
                    }
                    continue;
                }

                copyStorageRange(sourceStorage, rangeLoader, rowSegment.sourceOffset, rowSegment.count, columnSegment.sourceOffset, columnSegment.count, payload, descriptor.columns, rowSegment.outputOffset, columnSegment.outputOffset);
            }
        }

        return payload;
    };

    auto editedStorage = mv::pointdata::tiled::PointDataTiledStorage::fromGenerator(resultRows, resultColumns, elementSize, sourceStorage->rowTileSize(), sourceStorage->columnTileSize(), generator);
    editedStorage->setCacheCapacity(sourceStorage->cacheCapacity());
    editedStorage->setCacheCapacityBytes(sourceStorage->cacheCapacityBytes());
    editedStorage->setPackedTiles(sourceStorage->packedTiles(), sourceStorage->superTileRows(), sourceStorage->superTileColumns());
    editedStorage->setSerializationCodecName(sourceStorage->serializationCodecName());
    editedStorage->setLoaderThreadSafe(true);
    return editedStorage;
}

void visitSelectedColumns(const mv::pointdata::tiled::PointDataTiledStorage& storage, const std::uint32_t elementTypeIndex, const std::vector<std::uint64_t>& columnIds, const std::vector<std::uint64_t>* selectedRows, const PointDataAccessVisitor& visitor, FetchTiming* timing = nullptr)
{
    if (!visitor)
        throw std::invalid_argument("Point-data visitor is invalid");

    for (const auto column : columnIds)
    {
        if (column >= storage.columns())
            throw std::out_of_range("Point-data column ID is out of bounds");
    }

    const auto rowCount = selectedRows ? selectedRows->size() : static_cast<std::size_t>(storage.rows());
    if (columnIds.empty())
    {
        if (selectedRows)
        {
            for (const auto row : *selectedRows)
            {
                if (row >= storage.rows())
                    throw std::out_of_range("Point-data row ID is out of bounds");
            }
        }
        return;
    }
    if (rowCount == 0)
        return;

    std::vector<std::uint64_t> tileColumns;
    tileColumns.reserve(columnIds.size());
    for (const auto column : columnIds)
        tileColumns.push_back(column / storage.columnTileSize());
    std::sort(tileColumns.begin(), tileColumns.end());
    tileColumns.erase(std::unique(tileColumns.begin(), tileColumns.end()), tileColumns.end());

    const auto maxTileRowsPerBatch = std::max<std::size_t>(1, maxTilesPerLoadBatch / tileColumns.size());
    for (std::size_t rowBatchStart = 0; rowBatchStart < rowCount;)
    {
        std::vector<std::uint64_t> tileRows;
        tileRows.reserve(maxTileRowsPerBatch);
        auto rowBatchEnd = rowBatchStart;
        while (rowBatchEnd < rowCount)
        {
            const auto row = selectedRows ? selectedRows->at(rowBatchEnd) : static_cast<std::uint64_t>(rowBatchEnd);
            if (row >= storage.rows())
                throw std::out_of_range("Point-data row ID is out of bounds");

            const auto tileRow = row / storage.rowTileSize();
            const auto tileRowExists = std::find(tileRows.begin(), tileRows.end(), tileRow) != tileRows.end();
            if (!tileRowExists && tileRows.size() >= maxTileRowsPerBatch)
                break;
            if (!tileRowExists)
                tileRows.push_back(tileRow);
            ++rowBatchEnd;
        }
        std::sort(tileRows.begin(), tileRows.end());
        tileRows.erase(std::unique(tileRows.begin(), tileRows.end()), tileRows.end());

        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(tileRows.size() * tileColumns.size());
        for (const auto tileRow : tileRows)
        {
            for (const auto tileColumn : tileColumns)
                coordinates.emplace_back(tileRow, tileColumn);
        }

        const auto tiles = acquireTiles(storage, coordinates, timing);
        for (auto rowIndex = rowBatchStart; rowIndex < rowBatchEnd; ++rowIndex)
        {
            const auto row = selectedRows ? selectedRows->at(rowIndex) : static_cast<std::uint64_t>(rowIndex);
            const auto tileRow = row / storage.rowTileSize();
            const auto tileRowPosition = static_cast<std::size_t>(std::lower_bound(tileRows.begin(), tileRows.end(), tileRow) - tileRows.begin());

            for (std::size_t columnIndex = 0; columnIndex < columnIds.size();)
            {
                auto runEnd = columnIndex + 1;
                while (runEnd < columnIds.size() && columnIds[runEnd - 1] != std::numeric_limits<std::uint64_t>::max() && columnIds[runEnd] == columnIds[runEnd - 1] + 1)
                    ++runEnd;

                auto currentColumn = columnIds[columnIndex];
                while (columnIndex < runEnd)
                {
                    const auto tileColumn = currentColumn / storage.columnTileSize();
                    const auto tileColumnPosition = static_cast<std::size_t>(std::lower_bound(tileColumns.begin(), tileColumns.end(), tileColumn) - tileColumns.begin());
                    const auto& tile = tiles[tileRowPosition * tileColumns.size() + tileColumnPosition];
                    if (!tile || tile.columns() == 0 || tile.rows() == 0)
                        throw std::runtime_error("Unable to load tiled point-data payload for selected-column access");

                    const auto segmentEnd = std::min(columnIds[runEnd - 1] + 1, tile.columnOffset() + tile.columns());
                    const auto view = makeTileAccessView(tile, row - tile.rowOffset(), currentColumn - tile.columnOffset(), 1, segmentEnd - currentColumn, elementTypeIndex);
                    if (timing)
                        timing->visit(visitor, view);
                    else
                        visitor(view);
                    while (columnIndex < runEnd && columnIds[columnIndex] < segmentEnd)
                        ++columnIndex;
                    currentColumn = segmentEnd;
                }
            }
        }

        rowBatchStart = rowBatchEnd;
    }
}

void visitSelectedRows(const mv::pointdata::tiled::PointDataTiledStorage& storage, const std::uint32_t elementTypeIndex, const std::vector<std::uint64_t>& rowIds, const std::uint64_t firstColumn, const std::uint64_t columnCount, const PointDataAccessVisitor& visitor, FetchTiming* timing = nullptr)
{
    if (!visitor)
        throw std::invalid_argument("Point-data visitor is invalid");
    if (firstColumn > storage.columns() || columnCount > storage.columns() - firstColumn)
        throw std::out_of_range("Point-data row range is invalid");
    if (rowIds.empty())
        return;

    if (columnCount == 0)
    {
        for (const auto row : rowIds)
        {
            if (row >= storage.rows())
                throw std::out_of_range("Point-data row ID is out of bounds");
        }
        return;
    }

    const auto firstTileColumn = firstColumn / storage.columnTileSize();
    const auto lastTileColumn = (firstColumn + columnCount - 1) / storage.columnTileSize();
    const auto tileColumnCount = lastTileColumn - firstTileColumn + 1;
    const auto maxTileRowsPerBatch = std::max<std::size_t>(1, maxTilesPerLoadBatch / static_cast<std::size_t>(tileColumnCount));
    const auto endColumn = firstColumn + columnCount;

    for (std::size_t rowBatchStart = 0; rowBatchStart < rowIds.size();)
    {
        std::vector<std::uint64_t> tileRows;
        tileRows.reserve(maxTileRowsPerBatch);
        auto rowBatchEnd = rowBatchStart;
        while (rowBatchEnd < rowIds.size())
        {
            const auto row = rowIds[rowBatchEnd];
            if (row >= storage.rows())
                throw std::out_of_range("Point-data row ID is out of bounds");

            const auto tileRow = row / storage.rowTileSize();
            const auto tileRowExists = std::find(tileRows.begin(), tileRows.end(), tileRow) != tileRows.end();
            if (!tileRowExists && tileRows.size() >= maxTileRowsPerBatch)
                break;
            if (!tileRowExists)
                tileRows.push_back(tileRow);
            ++rowBatchEnd;
        }
        std::sort(tileRows.begin(), tileRows.end());
        tileRows.erase(std::unique(tileRows.begin(), tileRows.end()), tileRows.end());

        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(tileRows.size() * static_cast<std::size_t>(tileColumnCount));
        for (const auto tileRow : tileRows)
        {
            for (auto tileColumn = firstTileColumn; tileColumn <= lastTileColumn; ++tileColumn)
                coordinates.emplace_back(tileRow, tileColumn);
        }

        const auto tiles = acquireTiles(storage, coordinates, timing);
        for (auto rowIndex = rowBatchStart; rowIndex < rowBatchEnd; ++rowIndex)
        {
            const auto row = rowIds[rowIndex];
            const auto tileRow = row / storage.rowTileSize();
            const auto tileRowPosition = static_cast<std::size_t>(std::lower_bound(tileRows.begin(), tileRows.end(), tileRow) - tileRows.begin());
            auto column = firstColumn;
            while (column < endColumn)
            {
                const auto tileColumn = column / storage.columnTileSize();
                const auto tileColumnPosition = static_cast<std::size_t>(tileColumn - firstTileColumn);
                const auto& tile = tiles[tileRowPosition * static_cast<std::size_t>(tileColumnCount) + tileColumnPosition];
                if (!tile || tile.columns() == 0 || tile.rows() == 0)
                    throw std::runtime_error("Unable to load tiled point-data payload for selected-row access");

                const auto segmentEnd = std::min(endColumn, tile.columnOffset() + tile.columns());
                const auto view = makeTileAccessView(tile, row - tile.rowOffset(), column - tile.columnOffset(), 1, segmentEnd - column, elementTypeIndex);
                if (timing)
                    timing->visit(visitor, view);
                else
                    visitor(view);
                column = segmentEnd;
            }
        }

        rowBatchStart = rowBatchEnd;
    }
}

}

TiledPointsStorageBackend::TiledPointsStorageBackend(const std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage>& storage, const std::uint32_t elementTypeIndex) :
    _storage(storage),
    _elementTypeIndex(elementTypeIndex)
{
}

std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage> TiledPointsStorageBackend::create(const TiledStorageBackendCreationOptions& options, StorageBackendProgressCallback progress)
{
    if ((!options.generator && !options.packedSource) || options.rows == 0 || options.columns == 0 || options.elementSize == 0 || options.rowTileSize == 0 || options.columnTileSize == 0 || (options.packedTiles && (options.superTileRows == 0 || options.superTileColumns == 0)))
        throw std::invalid_argument("Invalid tiled storage creation options");

    const auto tileGenerator = options.generator ? options.generator : TiledStorageBackendCreationOptions::TileGenerator([](std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) -> QByteArray {
        throw std::logic_error("Packed tile source has no staging loader");
    });
    const auto storage = mv::pointdata::tiled::PointDataTiledStorage::fromGenerator(options.rows, options.columns, options.elementSize, options.rowTileSize, options.columnTileSize, [generator = tileGenerator](const mv::pointdata::tiled::TileDescriptor& descriptor) {
        return generator(descriptor.rowOffset, descriptor.columnOffset, descriptor.rows, descriptor.columns);
    }, std::move(progress), options.materializeGeneratedTiles, options.loaderThreadSafe, options.materializationWorkerCount, options.materializationChunkTileRows);

    storage->setCacheCapacity(options.cacheCapacity);
    storage->setCacheCapacityBytes(options.cacheCapacityBytes);
    storage->setPackedTiles(options.packedTiles, options.superTileRows, options.superTileColumns);
    storage->setSerializationCodecName(options.tileCodecName);
    storage->setLoaderThreadSafe(options.loaderThreadSafe);

    if (options.packedSource)
    {
        const auto& packedSource = *options.packedSource;
        if (packedSource.offsets.size() != packedSource.compressedSizes.size() || packedSource.offsets.size() != packedSource.uncompressedSizes.size() || packedSource.offsets.size() != packedSource.superTileIndices.size())
            throw std::invalid_argument("Packed tile source metadata has inconsistent lengths");

        std::vector<mv::util::PackedBlobBlock> blocks;
        blocks.reserve(packedSource.offsets.size());
        for (std::size_t index = 0; index < packedSource.offsets.size(); ++index)
            blocks.push_back({ packedSource.offsets[index], packedSource.compressedSizes[index], packedSource.uncompressedSizes[index] });

        storage->setPackedTileSource(packedSource.filePaths, packedSource.codecName, blocks, packedSource.superTileIndices, packedSource.sourceLifetime, options.generator ? [generator = options.generator](const mv::pointdata::tiled::TileDescriptor& descriptor) {
            return generator(descriptor.rowOffset, descriptor.columnOffset, descriptor.rows, descriptor.columns);
        } : mv::pointdata::tiled::PointDataTiledStorage::TileLoader {});
    }

    return storage;
}

std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage> TiledPointsStorageBackend::getStorage() const
{
    return _storage;
}

void TiledPointsStorageBackend::setStorage(std::shared_ptr<mv::pointdata::tiled::PointDataTiledStorage> storage)
{
    _storage = std::move(storage);
}

void TiledPointsStorageBackend::setLoaderThreadSafe(const bool threadSafe)
{
    if (_storage)
        _storage->setLoaderThreadSafe(threadSafe);
}

void TiledPointsStorageBackend::setRangeLoader(RangeLoader loader)
{
    _rangeLoader = std::move(loader);
}

void TiledPointsStorageBackend::persist(StorageBackendProgressCallback progress)
{
    if (!_storage)
        return;

    const auto serializedStorage = mv::pointdata::tiled::PointDataTiledSerialization::toVariantMap(*_storage, progress);
    _storage = mv::pointdata::tiled::PointDataTiledSerialization::fromVariantMap(serializedStorage, _storage->rows(), _storage->columns(), _storage->elementSize());
}

mv::workflow::UniqueWorkflowPlan TiledPointsStorageBackend::persistWorkflow()
{
    if (!_storage)
        return {};

    const auto storage = _storage;
    auto plan = std::make_unique<mv::workflow::WorkflowPlan>("Persist tiled point data");
    const auto serializeStage = plan->addNestedWorkflowStage("Serialize tiled point data", [storage](const mv::workflow::WorkflowPlan::Job&, const mv::workflow::SharedWorkflowExecutionContext&) {
        return mv::pointdata::tiled::PointDataTiledSerialization::toVariantMapWorkflow(*storage);
    });

    plan->addSequentialStage("Install persisted tiled storage", [this, storage, serializeStage](const mv::workflow::WorkflowPlan::Job&, const mv::workflow::SharedWorkflowExecutionContext& executionContext) {
        const auto serializedStorage = executionContext->takeOutput(serializeStage).toMap();
        _storage = mv::pointdata::tiled::PointDataTiledSerialization::fromVariantMap(serializedStorage, storage->rows(), storage->columns(), storage->elementSize());
    }, mv::workflow::WorkflowPlan::JobThreadAffinity::GuiThread);

    return plan;
}

StorageBackendType TiledPointsStorageBackend::getType() const
{
    return StorageBackendType::Tiled;
}

StorageBackendCapabilities TiledPointsStorageBackend::getCapabilities() const
{
    return getStorageBackendCapabilities(StorageBackendType::Tiled);
}

bool TiledPointsStorageBackend::supportsProjectResourceStaging() const
{
    return _storage && _storage->packedTiles();
}

std::unique_ptr<mv::gui::StorageBackendConversionAction> TiledPointsStorageBackend::createConversionAction(const StorageBackendType targetType, QObject* parent) const
{
    if (targetType == StorageBackendType::Tiled && _storage)
    {
        pointdata::storage::StorageBackendConfiguration configuration;
        configuration.rowTileSize    = _storage->rowTileSize();
        configuration.columnTileSize = _storage->columnTileSize();
        configuration.cacheCapacity  = _storage->cacheCapacity();
        configuration.cacheCapacityBytes = _storage->cacheCapacityBytes();
        configuration.packedTiles    = _storage->packedTiles();
        configuration.superTileRows  = _storage->superTileRows();
        configuration.superTileColumns = _storage->superTileColumns();
        configuration.tileCodecName = _storage->serializationCodecName();
        return std::make_unique<mv::gui::TiledStorageBackendConversionAction>(parent, _storage->rows(), _storage->columns(), _storage->elementSize(), configuration, true, true, _elementTypeIndex);
    }

    if (targetType == StorageBackendType::Dense && _storage)
        return std::make_unique<mv::gui::DenseStorageBackendConversionAction>(parent, _storage->rows(), _storage->columns(), _elementTypeIndex);

    if (targetType == StorageBackendType::Sparse && _storage)
    {
        const auto sourceTileRows = std::max<std::size_t>(1, _storage->rowTileSize());
        const auto chunkRows = sourceTileRows > 65536 / 3 ? 65536 : sourceTileRows * 3;
        return std::make_unique<mv::gui::SparseStorageBackendConversionAction>(parent, _storage->rows(), _storage->columns(), _elementTypeIndex, false, 4, chunkRows);
    }

    return {};
}

void TiledPointsStorageBackend::applyConfiguration(const StorageBackendConfigurationOptionsPtr& options)
{
    const auto configuration = std::dynamic_pointer_cast<const StorageBackendConfiguration>(options);

    if (!configuration || !_storage)
        throw std::invalid_argument("Missing tiled storage configuration");

    _storage->setCacheCapacity(configuration->cacheCapacity);
    _storage->setCacheCapacityBytes(configuration->cacheCapacityBytes);
    _storage->setSerializationCodecName(configuration->tileCodecName);
    _storage->setPackedTiles(configuration->packedTiles, configuration->superTileRows, configuration->superTileColumns);
}

std::uint64_t TiledPointsStorageBackend::getNumPoints() const
{
    return _storage ? _storage->rows() : 0;
}

std::uint64_t TiledPointsStorageBackend::getNumDimensions() const
{
    return _storage ? _storage->columns() : 0;
}

std::size_t TiledPointsStorageBackend::getElementSize() const
{
    return _storage ? _storage->elementSize() : 0;
}

std::uint32_t TiledPointsStorageBackend::getElementTypeIndex() const
{
    return _elementTypeIndex;
}

std::uint64_t TiledPointsStorageBackend::getStorageSizeBytes() const
{
    if (!_storage)
        return 0;

    if (_storage->rows() != 0 && _storage->columns() > std::numeric_limits<std::uint64_t>::max() / _storage->rows())
        throw std::overflow_error("Tiled point-data dimensions overflow the element count");
    const auto elementCount = _storage->rows() * _storage->columns();
    if (_storage->elementSize() != 0 && elementCount > std::numeric_limits<std::uint64_t>::max() / _storage->elementSize())
        throw std::overflow_error("Tiled point-data byte size exceeds the supported range");
    return elementCount * _storage->elementSize();
}

PointDataAccessView TiledPointsStorageBackend::getRow(const std::uint64_t row) const
{
    if (!_storage || row >= _storage->rows())
        return {};

    FetchTiming timing("getRow", 1, _storage->columns(), static_cast<bool>(_rangeLoader), *_storage);

    if (_storage->elementSize() == 0 || _storage->columns() > std::numeric_limits<std::size_t>::max() / _storage->elementSize())
        throw std::overflow_error("Tiled point-data row is too large");

    if (_rangeLoader)
    {
        const auto expectedSize = _storage->columns() * _storage->elementSize();
        if (expectedSize > static_cast<std::size_t>(std::numeric_limits<qsizetype>::max()))
            throw std::overflow_error("Strip-backed point-data row exceeds the supported size");
        auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, row, 1, 0, _storage->columns(), _storage->elementSize()); });
        return makeOwnedRangeView(bytes, 1, _storage->columns(), _storage->elementSize(), _elementTypeIndex);
    }

    auto values = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(_storage->columns() * _storage->elementSize()));

    const auto tileColumnCount = _storage->tileColumnCount();
    for (std::uint64_t firstTileColumn = 0; firstTileColumn < tileColumnCount; firstTileColumn += maxTilesPerLoadBatch)
    {
        const auto batchSize = std::min<std::uint64_t>(maxTilesPerLoadBatch, tileColumnCount - firstTileColumn);
        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(static_cast<std::size_t>(batchSize));
        for (std::uint64_t tileColumn = firstTileColumn; tileColumn < firstTileColumn + batchSize; ++tileColumn)
            coordinates.emplace_back(row / _storage->rowTileSize(), tileColumn);

        const auto tiles = acquireTiles(*_storage, coordinates, &timing);
        for (const auto& tile : tiles)
        {
            if (!tile || tile.columns() == 0 || tile.rows() == 0)
                throw std::runtime_error("Unable to load tiled point-data row");

            const auto source = static_cast<const std::uint8_t*>(tile.data()) + (row - tile.rowOffset()) * tile.columns() * tile.elementSize();
            const auto destinationOffset = tile.columnOffset() * _storage->elementSize();
            const auto byteCount = tile.columns() * _storage->elementSize();
            std::memcpy(values->data() + destinationOffset, source, static_cast<std::size_t>(byteCount));
        }
    }

    PointDataAccessView view;
    view.data              = reinterpret_cast<const char*>(values->data());
    view.rows              = 1;
    view.columns           = _storage->columns();
    view.rowStrideBytes    = _storage->columns() * _storage->elementSize();
    view.elementTypeIndex  = _elementTypeIndex;
    view.elementSizeBytes  = static_cast<std::uint32_t>(_storage->elementSize());
    view.lifetime          = std::shared_ptr<const void>(values, values->data());
    return view;
}

void TiledPointsStorageBackend::visitRows(const std::vector<std::uint64_t>& rowIds, const PointDataAccessVisitor& visitor) const
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable");

    FetchTiming timing("visitRows", rowIds.size(), _storage->columns(), static_cast<bool>(_rangeLoader), *_storage);

    if (!_rangeLoader)
    {
        visitSelectedRows(*_storage, _elementTypeIndex, rowIds, 0, _storage->columns(), visitor, &timing);
        return;
    }

    if (!visitor)
        throw std::invalid_argument("Point-data visitor is invalid");
    for (const auto row : rowIds)
    {
        if (row >= _storage->rows())
            throw std::out_of_range("Point-data row ID is out of bounds");
        auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, row, 1, 0, _storage->columns(), _storage->elementSize()); });
        const auto view = makeOwnedRangeView(bytes, 1, _storage->columns(), _storage->elementSize(), _elementTypeIndex);
        timing.visit(visitor, view);
    }
}

void TiledPointsStorageBackend::visitRange(const std::vector<std::uint64_t>& rowIds, const std::uint64_t firstColumn, const std::uint64_t columnCount, const PointDataAccessVisitor& visitor) const
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable");

    FetchTiming timing("visitRange(selected rows)", rowIds.size(), columnCount, static_cast<bool>(_rangeLoader), *_storage);

    if (!_rangeLoader)
    {
        visitSelectedRows(*_storage, _elementTypeIndex, rowIds, firstColumn, columnCount, visitor, &timing);
        return;
    }
    if (!visitor || firstColumn > _storage->columns() || columnCount > _storage->columns() - firstColumn)
        throw std::out_of_range("Point-data selected-row range is invalid");
    if (columnCount == 0)
    {
        for (const auto row : rowIds)
        {
            if (row >= _storage->rows())
                throw std::out_of_range("Point-data row ID is out of bounds");
        }
        return;
    }
    for (const auto row : rowIds)
    {
        if (row >= _storage->rows())
            throw std::out_of_range("Point-data row ID is out of bounds");
        auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, row, 1, firstColumn, columnCount, _storage->elementSize()); });
        const auto view = makeOwnedRangeView(bytes, 1, columnCount, _storage->elementSize(), _elementTypeIndex);
        timing.visit(visitor, view);
    }
}

void TiledPointsStorageBackend::visitColumns(const std::vector<std::uint64_t>& columnIds, const PointDataAccessVisitor& visitor) const
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable");

    FetchTiming timing("visitColumns", _storage->rows(), columnIds.size(), static_cast<bool>(_rangeLoader), *_storage);

    if (!_rangeLoader)
    {
        visitSelectedColumns(*_storage, _elementTypeIndex, columnIds, nullptr, visitor, &timing);
        return;
    }
    if (!visitor)
        throw std::invalid_argument("Point-data visitor is invalid");
    for (const auto column : columnIds)
    {
        if (column >= _storage->columns())
            throw std::out_of_range("Point-data column ID is out of bounds");
    }
    for (std::size_t first = 0; first < columnIds.size();)
    {
        auto end = first + 1;
        while (end < columnIds.size() && columnIds[end] == columnIds[end - 1] + 1)
            ++end;
        if (columnIds[first] >= _storage->columns() || columnIds[end - 1] >= _storage->columns())
            throw std::out_of_range("Point-data column ID is out of bounds");
        const auto count = columnIds[end - 1] - columnIds[first] + 1;
        constexpr std::uint64_t maxRangeBytes = 64ull * 1024ull * 1024ull;
        const auto bytesPerRow = count * _storage->elementSize();
        const auto batchRows = std::max<std::uint64_t>(1, maxRangeBytes / std::max<std::uint64_t>(1, bytesPerRow));
        for (std::uint64_t firstRow = 0; firstRow < _storage->rows();)
        {
            const auto rowCount = std::min(batchRows, _storage->rows() - firstRow);
            auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, firstRow, rowCount, columnIds[first], count, _storage->elementSize()); });
            const auto view = makeOwnedRangeView(bytes, rowCount, count, _storage->elementSize(), _elementTypeIndex);
            timing.visit(visitor, view);
            firstRow += rowCount;
        }
        first = end;
    }
}

void TiledPointsStorageBackend::visitColumns(const std::vector<std::uint64_t>& columnIds, const std::vector<std::uint64_t>& rowIds, const PointDataAccessVisitor& visitor) const
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable");

    FetchTiming timing("visitColumns(selected rows)", rowIds.size(), columnIds.size(), static_cast<bool>(_rangeLoader), *_storage);

    if (!_rangeLoader)
    {
        visitSelectedColumns(*_storage, _elementTypeIndex, columnIds, &rowIds, visitor, &timing);
        return;
    }
    if (!visitor)
        throw std::invalid_argument("Point-data visitor is invalid");
    for (const auto column : columnIds)
    {
        if (column >= _storage->columns())
            throw std::out_of_range("Point-data column ID is out of bounds");
    }
    for (const auto row : rowIds)
    {
        if (row >= _storage->rows())
            throw std::out_of_range("Point-data row ID is out of bounds");
        for (std::size_t first = 0; first < columnIds.size();)
        {
            auto end = first + 1;
            while (end < columnIds.size() && columnIds[end] == columnIds[end - 1] + 1)
                ++end;
            if (columnIds[first] >= _storage->columns() || columnIds[end - 1] >= _storage->columns())
                throw std::out_of_range("Point-data column ID is out of bounds");
            const auto count = columnIds[end - 1] - columnIds[first] + 1;
            auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, row, 1, columnIds[first], count, _storage->elementSize()); });
            const auto view = makeOwnedRangeView(bytes, 1, count, _storage->elementSize(), _elementTypeIndex);
            timing.visit(visitor, view);
            first = end;
        }
    }
}

void TiledPointsStorageBackend::visitRange(const std::uint64_t firstRow, const std::uint64_t rowCount, const std::uint64_t firstColumn, const std::uint64_t columnCount, const PointDataAccessVisitor& visitor) const
{
    if (!_storage || !visitor || firstRow > getNumPoints() || rowCount > getNumPoints() - firstRow || firstColumn > getNumDimensions() || columnCount > getNumDimensions() - firstColumn)
        throw std::out_of_range("Point-data range is invalid");

    if (rowCount == 0 || columnCount == 0)
        return;

    FetchTiming timing("visitRange", rowCount, columnCount, static_cast<bool>(_rangeLoader), *_storage);

    if (_rangeLoader)
    {
        constexpr std::uint64_t maxRangeBytes = 64ull * 1024ull * 1024ull;
        const auto bytesPerRow = columnCount * _storage->elementSize();
        const auto batchRows = std::max<std::uint64_t>(1, maxRangeBytes / std::max<std::uint64_t>(1, bytesPerRow));
        for (std::uint64_t completedRows = 0; completedRows < rowCount;)
        {
            const auto batchRowCount = std::min(batchRows, rowCount - completedRows);
            auto bytes = timing.loadRange([&] { return loadRangeBytes(_rangeLoader, firstRow + completedRows, batchRowCount, firstColumn, columnCount, _storage->elementSize()); });
            const auto view = makeOwnedRangeView(bytes, batchRowCount, columnCount, _storage->elementSize(), _elementTypeIndex);
            timing.visit(visitor, view);
            completedRows += batchRowCount;
        }
        return;
    }

    const auto firstTileRow = firstRow / _storage->rowTileSize();
    const auto lastTileRow = (firstRow + rowCount - 1) / _storage->rowTileSize();
    const auto firstTileColumn = firstColumn / _storage->columnTileSize();
    const auto lastTileColumn = (firstColumn + columnCount - 1) / _storage->columnTileSize();
    const auto tileColumnCount = lastTileColumn - firstTileColumn + 1;
    const auto tileRowBatchSize = std::max<std::uint64_t>(1, maxTilesPerLoadBatch / tileColumnCount);
    const auto endColumn = firstColumn + columnCount;

    for (auto tileRowBatchStart = firstTileRow; tileRowBatchStart <= lastTileRow;)
    {
        const auto remainingTileRows = lastTileRow + 1 - tileRowBatchStart;
        const auto tileRowBatchEnd = tileRowBatchStart + std::min(remainingTileRows, tileRowBatchSize);
        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(static_cast<std::size_t>((tileRowBatchEnd - tileRowBatchStart) * tileColumnCount));

        for (auto tileRow = tileRowBatchStart; tileRow < tileRowBatchEnd; ++tileRow)
            for (auto tileColumn = firstTileColumn; tileColumn <= lastTileColumn; ++tileColumn)
                coordinates.emplace_back(tileRow, tileColumn);

        const auto tiles = acquireTiles(*_storage, coordinates, &timing);

        const auto batchFirstRow = tileRowBatchStart * _storage->rowTileSize();
        const auto batchEndRow = tileRowBatchEnd > _storage->rows() / _storage->rowTileSize() ? _storage->rows() : tileRowBatchEnd * _storage->rowTileSize();
        for (auto row = std::max(firstRow, batchFirstRow); row < std::min(firstRow + rowCount, batchEndRow); ++row)
        {
            auto column = firstColumn;
            while (column < endColumn)
            {
                const auto tileColumn = column / _storage->columnTileSize();
                const auto tileIndex = static_cast<std::size_t>((row / _storage->rowTileSize() - tileRowBatchStart) * tileColumnCount + tileColumn - firstTileColumn);
                const auto& tile = tiles[tileIndex];
                if (!tile || tile.columns() == 0 || tile.rows() == 0)
                    throw std::runtime_error("Unable to load tiled point-data payload for range access");

                const auto segmentEnd = std::min(endColumn, tile.columnOffset() + tile.columns());

                const auto view = makeTileAccessView(tile, row - tile.rowOffset(), column - tile.columnOffset(), 1, segmentEnd - column, _elementTypeIndex);
                timing.visit(visitor, view);
                column = segmentEnd;
            }
        }

        tileRowBatchStart = tileRowBatchEnd;
    }
}

float TiledPointsStorageBackend::getValueAt(const std::uint64_t flatIndex) const
{
    return _storage ? _storage->valueAt(flatIndex, _elementTypeIndex) : 0.0f;
}

void TiledPointsStorageBackend::appendPoints(const PointDataAccessView& values)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");

    insertPoints(_storage->rows(), values);
}

void TiledPointsStorageBackend::insertPoints(const std::uint64_t pointIndex, const PointDataAccessView& values)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");
    if (pointIndex > _storage->rows())
        throw std::out_of_range("Point-data insertion index is out of bounds");
    if (values.columns != _storage->columns())
        throw std::invalid_argument("Inserted point rows must contain every existing dimension");
    if (_storage->columns() == 0 && values.rows != 0)
        throw std::invalid_argument("Cannot insert points into a matrix with no dimensions");
    if (values.rows > std::numeric_limits<std::uint64_t>::max() - _storage->rows())
        throw std::overflow_error("Point-data row count exceeds the supported range");
    validateMatrixExtent(_storage->rows() + values.rows, _storage->columns(), _storage->elementSize());

    auto insertedData = copyMutationInput(values, _elementTypeIndex, _storage->elementSize());
    if (values.rows == 0)
        return;

    _storage = createEditedStorage(_storage, _rangeLoader, true, true, pointIndex, values.rows, std::move(insertedData));
    _rangeLoader = {};
}

void TiledPointsStorageBackend::removePoints(const std::uint64_t firstPoint, const std::uint64_t pointCount)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");
    if (firstPoint > _storage->rows() || pointCount > _storage->rows() - firstPoint)
        throw std::out_of_range("Point-data removal range is out of bounds");
    if (pointCount == 0)
        return;

    _storage = createEditedStorage(_storage, _rangeLoader, true, false, firstPoint, pointCount, {});
    _rangeLoader = {};
}

void TiledPointsStorageBackend::appendDimensions(const PointDataAccessView& values)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");

    insertDimensions(_storage->columns(), values);
}

void TiledPointsStorageBackend::insertDimensions(const std::uint64_t dimensionIndex, const PointDataAccessView& values)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");
    if (dimensionIndex > _storage->columns())
        throw std::out_of_range("Point-data dimension insertion index is out of bounds");
    if (values.rows != _storage->rows())
        throw std::invalid_argument("Inserted dimensions must contain one value for every existing point");
    if (values.columns > std::numeric_limits<std::uint64_t>::max() - _storage->columns())
        throw std::overflow_error("Point-data dimension count exceeds the supported range");
    validateMatrixExtent(_storage->rows(), _storage->columns() + values.columns, _storage->elementSize());

    auto insertedData = copyMutationInput(values, _elementTypeIndex, _storage->elementSize());
    if (values.columns == 0)
        return;

    _storage = createEditedStorage(_storage, _rangeLoader, false, true, dimensionIndex, values.columns, std::move(insertedData));
    _rangeLoader = {};
}

void TiledPointsStorageBackend::removeDimensions(const std::uint64_t firstDimension, const std::uint64_t dimensionCount)
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for structural mutation");
    if (firstDimension > _storage->columns() || dimensionCount > _storage->columns() - firstDimension)
        throw std::out_of_range("Point-data dimension removal range is out of bounds");
    if (dimensionCount == _storage->columns() && _storage->rows() != 0)
        throw std::invalid_argument("Cannot remove every dimension while point rows remain");
    if (dimensionCount == 0)
        return;

    _storage = createEditedStorage(_storage, _rangeLoader, false, false, firstDimension, dimensionCount, {});
    _rangeLoader = {};
}

void TiledPointsStorageBackend::materialize(char* destination, StorageBackendProgressCallback progress) const
{
    if (!_storage)
        throw std::logic_error("Tiled point-data storage is unavailable for materialization");

    const auto tileRows = _storage->tileRowCount();
    const auto tileColumns = _storage->tileColumnCount();
    const auto totalTiles = tileRows * tileColumns;
    if (!destination && totalTiles != 0)
        throw std::invalid_argument("Tiled materialization destination is null");

    if (progress)
        progress(0.0f);

    if (_rangeLoader)
    {
        constexpr std::uint64_t maxRangeBytes = 64ull * 1024ull * 1024ull;
        if (_storage->elementSize() != 0 && _storage->columns() > std::numeric_limits<std::uint64_t>::max() / _storage->elementSize())
            throw std::overflow_error("Strip-backed point-data row exceeds the supported size");
        const auto bytesPerRow = _storage->columns() * _storage->elementSize();
        const auto chunkRows = std::max<std::uint64_t>(1, maxRangeBytes / std::max<std::uint64_t>(1, bytesPerRow));
        for (std::uint64_t firstRow = 0; firstRow < _storage->rows();)
        {
            const auto rowCount = std::min(chunkRows, _storage->rows() - firstRow);
            const auto bytes = loadRangeBytes(_rangeLoader, firstRow, rowCount, 0, _storage->columns(), _storage->elementSize());
            std::memcpy(destination + firstRow * bytesPerRow, bytes->constData(), static_cast<std::size_t>(bytes->size()));
            firstRow += rowCount;
            if (progress)
                progress(static_cast<float>(firstRow) / static_cast<float>(_storage->rows()));
        }
        if (_storage->rows() == 0 && progress)
            progress(1.0f);
        return;
    }

    const auto rowBatchSize = tileColumns == 0 ? 1 : std::max<std::uint64_t>(1, maxTilesPerLoadBatch / tileColumns);
    const auto progressInterval = std::max<std::uint64_t>(1, totalTiles / 100);
    std::uint64_t completedTiles = 0;

    for (std::uint64_t tileRowBatchStart = 0; tileRowBatchStart < tileRows;)
    {
        const auto tileRowBatchEnd = tileRowBatchStart + std::min(tileRows - tileRowBatchStart, rowBatchSize);
        std::vector<TileCoordinate> coordinates;
        coordinates.reserve(static_cast<std::size_t>((tileRowBatchEnd - tileRowBatchStart) * tileColumns));
        for (auto tileRow = tileRowBatchStart; tileRow < tileRowBatchEnd; ++tileRow)
        {
            for (std::uint64_t tileColumn = 0; tileColumn < tileColumns; ++tileColumn)
                coordinates.emplace_back(tileRow, tileColumn);
        }

        const auto tiles = acquireTiles(*_storage, coordinates);
        for (std::size_t index = 0; index < tiles.size(); ++index)
        {
            const auto& tile = tiles[index];
            if (!tile)
                throw std::runtime_error("Unable to load tiled point-data payload for materialization");

            for (std::uint64_t row = 0; row < tile.rows(); ++row)
            {
                std::memcpy(
                    destination + ((tile.rowOffset() + row) * _storage->columns() + tile.columnOffset()) * _storage->elementSize(),
                    static_cast<const char*>(tile.data()) + row * tile.columns() * _storage->elementSize(),
                    static_cast<std::size_t>(tile.columns() * _storage->elementSize()));
            }

            ++completedTiles;
            if (progress && (completedTiles == 1 || completedTiles == totalTiles || completedTiles % progressInterval == 0))
                progress(static_cast<float>(completedTiles) / static_cast<float>(totalTiles));
        }

        tileRowBatchStart = tileRowBatchEnd;
    }

    if (progress && totalTiles == 0)
        progress(1.0f);
}

}

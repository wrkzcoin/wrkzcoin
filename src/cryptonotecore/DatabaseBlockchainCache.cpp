// Copyright (c) 2012-2017, The CryptoNote developers, The Bytecoin developers
// Copyright (c) 2014-2018, The Monero Project
// Copyright (c) 2018-2019, The TurtleCoin Developers
// Copyright (c) 2018-2026, The WrkzCoin developers
//
// Please see the included LICENSE file for more information.

#include "BlockchainUtils.h"
#include "DBUtils.h"
#include "crypto/hash.h"
#include "serialization/KVBinaryCommon.h"

#include <algorithm>
#include <common/CryptoNoteTools.h>
#include <common/ScopeExit.h>
#include <common/ShuffleGenerator.h>
#include <common/StringTools.h>
#include <common/TransactionExtra.h>
#include <chrono>
#include <cstdio>
#include <deque>
#include <iterator>
#include <tuple>
#include <utilities/ParseExtra.h>
#include <cryptonotecore/BlockchainStorage.h>
#include <cryptonotecore/CryptoNoteBasicImpl.h>
#include <cryptonotecore/DatabaseBlockchainCache.h>
#include <cstdlib>
#include <ctime>
#include <variant>

namespace CryptoNote
{
    namespace
    {
        const uint32_t ONE_DAY_SECONDS = 60 * 60 * 24;

        const CachedBlockInfo NULL_CACHED_BLOCK_INFO {Constants::NULL_HASH, 0, 0, 0, 0, 0};

        /* A block whose timestamp is within this many seconds of now is treated
         * as being at the tip of the chain, and is written durably. Anything
         * older than this is history we are catching up on, and is written
         * without an fsync - see shouldSyncBlockWrite(). */
        const uint64_t BLOCK_WRITE_TIP_WINDOW_SECONDS = CryptoNote::parameters::DIFFICULTY_TARGET * 30;

        /* Force a durable write at least this often regardless of timestamps, so
         * that a wrong system clock cannot turn the whole of initial sync into
         * one unbounded non-durable run. */
        const uint32_t BLOCK_WRITE_FORCED_SYNC_INTERVAL = 1000;

        /* Decide whether pushing this block should fsync the write-ahead log.
         *
         * Every batch is atomic either way, and the last block index is written
         * in the same batch as the block itself, so a non-durable write can only
         * ever cost us whole trailing blocks - never a partially applied one.
         * Those blocks are simply re-requested from peers on the next start.
         * Trading that for one fsync per block removes millions of fsyncs from
         * an initial sync. */
        bool shouldSyncBlockWrite(uint32_t blockIndex, uint64_t blockTimestamp)
        {
            if (blockIndex % BLOCK_WRITE_FORCED_SYNC_INTERVAL == 0)
            {
                return true;
            }

            const uint64_t now = static_cast<uint64_t>(std::time(nullptr));

            /* Timestamps ahead of us are still tip blocks, just from a peer whose
             * clock runs fast. Only blocks comfortably in the past are history. */
            if (blockTimestamp >= now)
            {
                return true;
            }

            return (now - blockTimestamp) <= BLOCK_WRITE_TIP_WINDOW_SECONDS;
        }

        // returns KeyOutputInfos in the same order as globalIndexes are
        bool requestKeyOutputInfos(
            IBlockchainCache::Amount amount,
            Common::ArrayView<uint32_t> globalIndexes,
            IDataBase &database,
            std::vector<KeyOutputInfo> &result)
        {
            BlockchainReadBatch readBatch;
            result.reserve(result.size() + globalIndexes.getSize());

            for (auto globalIndex : globalIndexes)
            {
                readBatch.requestKeyOutputInfo(amount, globalIndex);
            }

            auto dbResult = database.read(readBatch);
            if (dbResult)
            {
                return false;
            }

            try
            {
                auto readResult = readBatch.extractResult();
                const auto &keyOutputInfoMap = readResult.getKeyOutputInfo();
                for (auto globalIndex : globalIndexes)
                {
                    result.push_back(keyOutputInfoMap.at(std::make_pair(amount, globalIndex)));
                }
            }
            catch (std::exception &)
            {
                return false;
            }

            return true;
        }

        bool requestCachedTransactionInfos(
            const std::vector<Crypto::Hash> &transactionHashes,
            IDataBase &database,
            std::vector<CachedTransactionInfo> &result)
        {
            result.reserve(result.size() + transactionHashes.size());

            BlockchainReadBatch transactionsBatch;
            std::for_each(
                transactionHashes.begin(), transactionHashes.end(), [&transactionsBatch](const Crypto::Hash &hash) {
                    transactionsBatch.requestCachedTransaction(hash);
                });
            auto dbResult = database.read(transactionsBatch);
            if (dbResult)
            {
                return false;
            }

            auto readResult = transactionsBatch.extractResult();
            const auto &transactions = readResult.getCachedTransactions();
            if (transactions.size() != transactionHashes.size())
            {
                return false;
            }

            for (const auto &hash : transactionHashes)
            {
                result.push_back(transactions.at(hash));
            }

            return true;
        }

        bool requestExtendedTransactionInfos(
            const std::vector<Crypto::Hash> &transactionHashes,
            IDataBase &database,
            std::vector<ExtendedTransactionInfo> &result)
        {
            result.reserve(result.size() + transactionHashes.size());

            BlockchainReadBatch transactionsBatch;
            std::for_each(
                transactionHashes.begin(), transactionHashes.end(), [&transactionsBatch](const Crypto::Hash &hash) {
                    transactionsBatch.requestCachedTransaction(hash);
                });
            auto dbResult = database.read(transactionsBatch);
            if (dbResult)
            {
                return false;
            }

            auto readResult = transactionsBatch.extractResult();
            const auto &transactions = readResult.getCachedTransactions();

            std::unordered_set<Crypto::Hash> uniqueTransactionHashes(
                transactionHashes.begin(), transactionHashes.end());
            if (transactions.size() != uniqueTransactionHashes.size())
            {
                return false;
            }

            for (const auto &hash : transactionHashes)
            {
                result.push_back(transactions.at(hash));
            }

            return true;
        }

        uint64_t roundToMidnight(uint64_t timestamp)
        {
            if (timestamp > static_cast<uint64_t>(std::numeric_limits<time_t>::max()))
            {
                throw std::runtime_error("Timestamp is too big");
            }

            return static_cast<uint64_t>((timestamp / ONE_DAY_SECONDS) * ONE_DAY_SECONDS);
        }

        std::pair<std::optional<uint32_t>, bool>
            requestClosestBlockIndexByTimestamp(uint64_t timestamp, IDataBase &database)
        {
            std::pair<std::optional<uint32_t>, bool> result = {{}, false};

            BlockchainReadBatch readBatch;
            readBatch.requestClosestTimestampBlockIndex(timestamp);
            auto dbResult = database.read(readBatch);
            if (dbResult)
            {
                return result;
            }

            result.second = true;
            auto readResult = readBatch.extractResult();
            if (readResult.getClosestTimestampBlockIndex().count(timestamp))
            {
                result.first = readResult.getClosestTimestampBlockIndex().at(timestamp);
            }

            return result;
        }

        bool requestRawBlock(IDataBase &database, uint32_t blockIndex, RawBlock &block)
        {
            auto batch = BlockchainReadBatch().requestRawBlock(blockIndex);

            auto error = database.read(batch);
            if (error)
            {
                // may be throw in all similiar functions???
                return false;
            }

            auto result = batch.extractResult();
            if (result.getRawBlocks().count(blockIndex) == 0)
            {
                return false;
            }

            block = result.getRawBlocks().at(blockIndex);
            return true;
        }

        /* Rough per transaction cost, used only to decide how many blocks'
         * transaction bodies it is safe to pull out of the database at once.
         * Deliberately on the small side so the real byte budget, applied once
         * the blocks are assembled, stays the binding limit. */
        constexpr uint64_t ESTIMATED_WALLET_SYNC_TRANSACTION_BYTES = 512;

        WalletTypes::RawTransaction toWalletRawTransaction(const CachedTransactionInfo &txInfo)
        {
            WalletTypes::RawTransaction tx;

            tx.hash = txInfo.transactionHash;
            tx.transactionPublicKey = txInfo.transactionPublicKey;
            tx.unlockTime = txInfo.unlockTime;
            tx.paymentID = txInfo.paymentId;
            tx.keyInputs = txInfo.keyInputs;

            size_t globalKeyOutputIndex = 0;
            for (size_t i = 0; i < txInfo.outputs.size(); ++i)
            {
                if (!std::holds_alternative<KeyOutput>(txInfo.outputs[i]))
                {
                    continue;
                }

                WalletTypes::KeyOutput output;
                output.key = std::get<KeyOutput>(txInfo.outputs[i]).key;
                output.amount = i < txInfo.outputAmounts.size() ? txInfo.outputAmounts[i] : 0;

                if (globalKeyOutputIndex < txInfo.globalIndexes.size())
                {
                    output.globalOutputIndex = txInfo.globalIndexes[globalKeyOutputIndex++];
                }

                tx.keyOutputs.push_back(output);
            }

            return tx;
        }

        WalletTypes::RawCoinbaseTransaction toWalletRawCoinbaseTransaction(const CachedTransactionInfo &txInfo)
        {
            WalletTypes::RawCoinbaseTransaction tx;

            tx.hash = txInfo.transactionHash;
            tx.transactionPublicKey = txInfo.transactionPublicKey;
            tx.unlockTime = txInfo.unlockTime;

            size_t globalKeyOutputIndex = 0;
            for (size_t i = 0; i < txInfo.outputs.size(); ++i)
            {
                if (!std::holds_alternative<KeyOutput>(txInfo.outputs[i]))
                {
                    continue;
                }

                WalletTypes::KeyOutput output;
                output.key = std::get<KeyOutput>(txInfo.outputs[i]).key;
                output.amount = i < txInfo.outputAmounts.size() ? txInfo.outputAmounts[i] : 0;

                if (globalKeyOutputIndex < txInfo.globalIndexes.size())
                {
                    output.globalOutputIndex = txInfo.globalIndexes[globalKeyOutputIndex++];
                }

                tx.keyOutputs.push_back(output);
            }

            return tx;
        }

        Transaction extractTransaction(const RawBlock &block, uint32_t transactionIndex)
        {
            assert(transactionIndex < block.transactions.size() + 1);

            if (transactionIndex != 0)
            {
                Transaction transaction;
                if (!fromBinaryArray(transaction, block.transactions[transactionIndex - 1]))
                {
                    throw std::runtime_error("Failed to deserialize transaction at index " + std::to_string(transactionIndex));
                }
                return transaction;
            }

            BlockTemplate blockTemplate;
            if (!fromBinaryArray(blockTemplate, block.block))
            {
                throw std::runtime_error("Failed to deserialize block template");
            }
            return blockTemplate.baseTransaction;
        }

        size_t requestPaymentIdTransactionsCount(IDataBase &database, const Crypto::Hash &paymentId)
        {
            auto batch = BlockchainReadBatch().requestTransactionCountByPaymentId(paymentId);
            auto error = database.read(batch);

            if (error)
            {
                throw std::system_error(error, "Error while reading transactions count by payment id");
            }

            auto result = batch.extractResult();
            if (result.getTransactionCountByPaymentIds().count(paymentId) == 0)
            {
                return 0;
            }

            return result.getTransactionCountByPaymentIds().at(paymentId);
        }

        bool requestPaymentId(IDataBase &database, const Crypto::Hash &transactionHash, Crypto::Hash &paymentId)
        {
            std::vector<CachedTransactionInfo> cachedTransactions;

            if (!requestCachedTransactionInfos({transactionHash}, database, cachedTransactions))
            {
                return false;
            }

            if (cachedTransactions.empty())
            {
                return false;
            }

            RawBlock block;
            if (!requestRawBlock(database, cachedTransactions[0].blockIndex, block))
            {
                return false;
            }

            Transaction transaction = extractTransaction(block, cachedTransactions[0].transactionIndex);
            return getPaymentIdFromTxExtra(transaction.extra, paymentId);
        }

        uint32_t requestKeyOutputGlobalIndexesCountForAmount(IBlockchainCache::Amount amount, IDataBase &database)
        {
            auto batch = BlockchainReadBatch().requestKeyOutputGlobalIndexesCountForAmount(amount);
            auto dbError = database.read(batch);
            if (dbError)
            {
                throw std::system_error(dbError, "Cannot perform requestKeyOutputGlobalIndexesCountForAmount query");
            }

            auto result = batch.extractResult();

            if (result.getKeyOutputGlobalIndexesCountForAmounts().count(amount) != 0)
            {
                return result.getKeyOutputGlobalIndexesCountForAmounts().at(amount);
            }
            else
            {
                return 0;
            }
        }

        /* Random-access iterator over the key outputs for one amount, each
           fetched from the database on dereference. Replaces
           boost::iterator_facade, which synthesised these operators from
           dereference/equal/increment/decrement/advance/distance_to. */
        class DbOutputConstIterator
        {
          public:
            using iterator_category = std::random_access_iterator_tag;

            using value_type = uint32_t;

            using difference_type = std::ptrdiff_t;

            using pointer = const uint32_t *;

            using reference = const uint32_t &;

            DbOutputConstIterator(
                std::function<uint32_t(IBlockchainCache::Amount amount, uint32_t globalOutputIndex)> retriever_,
                IBlockchainCache::Amount amount_,
                uint32_t globalOutputIndex_):
                retriever(retriever_),
                amount(amount_),
                globalOutputIndex(globalOutputIndex_)
            {
            }

            reference operator*() const
            {
                cachedValue = retriever(amount, globalOutputIndex);
                return cachedValue;
            }

            pointer operator->() const
            {
                return &**this;
            }

            /* By value: a reference would point into a temporary iterator's
               cachedValue. std::lower_bound does not use this, but the
               random-access requirements include it. */
            value_type operator[](difference_type n) const
            {
                return retriever(amount, globalOutputIndex + static_cast<uint32_t>(n));
            }

            DbOutputConstIterator &operator++()
            {
                ++globalOutputIndex;
                return *this;
            }

            DbOutputConstIterator operator++(int)
            {
                DbOutputConstIterator copy = *this;
                ++globalOutputIndex;
                return copy;
            }

            DbOutputConstIterator &operator--()
            {
                --globalOutputIndex;
                return *this;
            }

            DbOutputConstIterator operator--(int)
            {
                DbOutputConstIterator copy = *this;
                --globalOutputIndex;
                return copy;
            }

            DbOutputConstIterator &operator+=(difference_type n)
            {
                assert(n >= -static_cast<difference_type>(globalOutputIndex));
                globalOutputIndex += static_cast<uint32_t>(n);
                return *this;
            }

            DbOutputConstIterator &operator-=(difference_type n)
            {
                return *this += -n;
            }

            DbOutputConstIterator operator+(difference_type n) const
            {
                DbOutputConstIterator copy = *this;
                return copy += n;
            }

            DbOutputConstIterator operator-(difference_type n) const
            {
                DbOutputConstIterator copy = *this;
                return copy -= n;
            }

            difference_type operator-(const DbOutputConstIterator &other) const
            {
                return static_cast<difference_type>(globalOutputIndex)
                       - static_cast<difference_type>(other.globalOutputIndex);
            }

            bool operator==(const DbOutputConstIterator &other) const
            {
                return globalOutputIndex == other.globalOutputIndex;
            }

            bool operator!=(const DbOutputConstIterator &other) const
            {
                return !(*this == other);
            }

            bool operator<(const DbOutputConstIterator &other) const
            {
                return globalOutputIndex < other.globalOutputIndex;
            }

            bool operator>(const DbOutputConstIterator &other) const
            {
                return other < *this;
            }

            bool operator<=(const DbOutputConstIterator &other) const
            {
                return !(other < *this);
            }

            bool operator>=(const DbOutputConstIterator &other) const
            {
                return !(*this < other);
            }

          private:
            std::function<uint32_t(IBlockchainCache::Amount amount, uint32_t globalOutputIndex)> retriever;

            IBlockchainCache::Amount amount;

            uint32_t globalOutputIndex;

            mutable uint32_t cachedValue;
        };

        /* The block a key output was created in, by its global index. Used to
           binary search the outputs of one amount by height; see
           getKeyOutputsCountForAmount. */
        uint32_t
            retrieveKeyOutputBlockIndex(IBlockchainCache::Amount amount, uint32_t globalOutputIndex, IDataBase &database)
        {
            BlockchainReadBatch batch;
            auto dbError = database.read(batch.requestKeyOutputInfo(amount, globalOutputIndex));
            if (dbError)
            {
                throw std::system_error(dbError, "Error during retrieving key output by global output index");
            }

            auto result = batch.extractResult();

            try
            {
                return result.getKeyOutputInfo().at(std::make_pair(amount, globalOutputIndex)).blockIndex;
            }
            catch (std::exception &)
            {
                throw std::runtime_error(
                    "Couldn't find key output for amount " + std::to_string(amount) + " with global output index "
                    + std::to_string(globalOutputIndex));
            }
        }

        std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> getMinGlobalIndexesByAmount(
            const std::map<IBlockchainCache::Amount, std::vector<IBlockchainCache::GlobalOutputIndex>> &outputIndexes)
        {
            std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> minIndexes;
            for (const auto &kv : outputIndexes)
            {
                auto min = std::min_element(kv.second.begin(), kv.second.end());
                if (min == kv.second.end())
                {
                    continue;
                }

                minIndexes.emplace(kv.first, *min);
            }

            return minIndexes;
        }

        /* The global indexes a transaction's key outputs took, grouped by amount -
           what a rewind needs to know how far to wind each amount's count back.
           Records written before amountToKeyIndexes stopped being stored carry it;
           newer ones leave it empty, and the same answer comes from outputAmounts
           and globalIndexes, which the record keeps for wallet sync anyway. */
        std::map<IBlockchainCache::Amount, std::vector<IBlockchainCache::GlobalOutputIndex>>
            keyIndexesByAmount(const ExtendedTransactionInfo &transaction)
        {
            if (!transaction.amountToKeyIndexes.empty())
            {
                return transaction.amountToKeyIndexes;
            }

            std::map<IBlockchainCache::Amount, std::vector<IBlockchainCache::GlobalOutputIndex>> result;
            size_t keyOutputIndex = 0;

            for (size_t i = 0; i < transaction.outputs.size(); ++i)
            {
                if (!std::holds_alternative<KeyOutput>(transaction.outputs[i]))
                {
                    continue;
                }

                if (i >= transaction.outputAmounts.size() || keyOutputIndex >= transaction.globalIndexes.size())
                {
                    throw std::runtime_error(
                        "Transaction record " + Common::podToHex(transaction.transactionHash)
                        + " has fewer output amounts or global indexes than key outputs");
                }

                result[transaction.outputAmounts[i]].push_back(transaction.globalIndexes[keyOutputIndex++]);
            }

            return result;
        }

        void mergeOutputsSplitBoundaries(
            std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> &dest,
            const std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> &src)
        {
            for (const auto &elem : src)
            {
                auto it = dest.find(elem.first);
                if (it == dest.end())
                {
                    dest.emplace(elem.first, elem.second);
                    continue;
                }

                if (it->second > elem.second)
                {
                    it->second = elem.second;
                }
            }
        }

        void cutTail(std::deque<CachedBlockInfo> &cache, size_t count)
        {
            if (count >= cache.size())
            {
                cache.clear();
                return;
            }

            cache.erase(std::next(cache.begin(), cache.size() - count), cache.end());
        }

        const std::string DB_VERSION_KEY = "db_scheme_version";

        class DatabaseVersionReadBatch : public IReadBatch
        {
          public:
            virtual ~DatabaseVersionReadBatch() {}

            virtual std::vector<std::string> getRawKeys() const override
            {
                return {DB_VERSION_KEY};
            }

            virtual void
                submitRawResult(const std::vector<std::string> &values, const std::vector<bool> &resultStates) override
            {
                assert(values.size() == 1);
                assert(resultStates.size() == values.size());

                if (!resultStates[0])
                {
                    return;
                }

                version = static_cast<uint32_t>(std::atoi(values[0].c_str()));
            }

            std::optional<uint32_t> getDbSchemeVersion()
            {
                return version;
            }

          private:
            std::optional<uint32_t> version;
        };

        class DatabaseVersionWriteBatch : public IWriteBatch
        {
          public:
            DatabaseVersionWriteBatch(uint32_t version): schemeVersion(version) {}

            virtual ~DatabaseVersionWriteBatch() {}

            virtual std::vector<std::pair<std::string, std::string>> extractRawDataToInsert() override
            {
                return {make_pair(DB_VERSION_KEY, std::to_string(schemeVersion))};
            }

            virtual std::vector<std::string> extractRawKeysToRemove() override
            {
                return {};
            }

          private:
            uint32_t schemeVersion;
        };

        const uint32_t CURRENT_DB_SCHEME_VERSION = 4;

    } // namespace

    struct DatabaseBlockchainCache::ExtendedPushedBlockInfo
    {
        PushedBlockInfo pushedBlockInfo;
        uint64_t timestamp;
    };

    DatabaseBlockchainCache::DatabaseBlockchainCache(
        const Currency &curr,
        IDataBase &dataBase,
        IBlockchainCacheFactory &blockchainCacheFactory,
        std::shared_ptr<Logging::ILogger> _logger,
        uint32_t liteHeight):
        currency(curr),
        database(dataBase),
        blockchainCacheFactory(blockchainCacheFactory),
        logger(_logger, "DatabaseBlockchainCache"),
        liteHeight(liteHeight)
    {
        DatabaseVersionReadBatch readBatch;
        auto ec = database.read(readBatch);
        if (ec)
        {
            throw std::system_error(ec);
        }

        auto version = readBatch.getDbSchemeVersion();
        if (!version)
        {
            logger(Logging::DEBUGGING) << "DB scheme version not found, writing: " << CURRENT_DB_SCHEME_VERSION;

            DatabaseVersionWriteBatch writeBatch(CURRENT_DB_SCHEME_VERSION);
            auto writeError = database.write(writeBatch);
            if (writeError)
            {
                throw std::system_error(writeError);
            }
        }
        else
        {
            logger(Logging::DEBUGGING) << "Current db scheme version: " << *version;
        }

        // A stored index of zero means genesis is already indexed.
        topBlockIndex = readLastBlockIndex();
        if (!topBlockIndex.has_value())
        {
            logger(Logging::DEBUGGING) << "No last block index found, adding genesis block";
            addGenesisBlock(CachedBlock(currency.genesisBlock()));
            topBlockIndex = 0;
        }
    }

    bool DatabaseBlockchainCache::checkDBSchemeVersion(IDataBase &database, std::shared_ptr<Logging::ILogger> _logger)
    {
        Logging::LoggerRef logger(_logger, "DatabaseBlockchainCache");

        DatabaseVersionReadBatch readBatch;
        auto ec = database.read(readBatch);
        if (ec)
        {
            throw std::system_error(ec);
        }

        auto version = readBatch.getDbSchemeVersion();
        if (!version)
        {
            // DB scheme version not found. Looks like it was just created.
            return true;
        }
        else if (*version < CURRENT_DB_SCHEME_VERSION)
        {
            /* Reports only. What to do about it is the caller's decision, and the
               answer is not to delete anything on its own initiative. */
            logger(Logging::WARNING) << "DB scheme version is less than expected. Expected version "
                                     << CURRENT_DB_SCHEME_VERSION << ". Actual version " << *version << ".";
            return false;
        }
        else if (*version > CURRENT_DB_SCHEME_VERSION)
        {
            logger(Logging::ERROR) << "DB scheme version is greater than expected. Expected version "
                                   << CURRENT_DB_SCHEME_VERSION << ". Actual version " << *version
                                   << ". Please update your software.";
            throw std::runtime_error("DB scheme version is greater than expected");
        }
        else
        {
            return true;
        }
    }

    void DatabaseBlockchainCache::deleteClosestTimestampBlockIndex(
        BlockchainWriteBatch &writeBatch,
        uint32_t splitBlockIndex)
    {
        auto batch = BlockchainReadBatch().requestCachedBlock(splitBlockIndex);
        auto blockResult = readDatabase(batch);
        auto timestamp = getCachedBlockInfo(splitBlockIndex).timestamp;

        auto midnight = roundToMidnight(timestamp);
        auto timestampResult = requestClosestBlockIndexByTimestamp(midnight, database);
        if (!timestampResult.second)
        {
            logger(Logging::ERROR)
                << "deleteClosestTimestampBlockIndex error: get closest timestamp block index, database read failed";
            throw std::runtime_error("Couldn't get closest timestamp block index");
        }

        assert(bool(timestampResult.first));

        auto blockIndex = *timestampResult.first;
        assert(splitBlockIndex >= blockIndex);

        if (splitBlockIndex != blockIndex)
        {
            midnight += ONE_DAY_SECONDS;
        }

        BlockchainReadBatch midnightBatch;
        while (readDatabase(midnightBatch.requestClosestTimestampBlockIndex(midnight))
                   .getClosestTimestampBlockIndex()
                   .count(midnight))
        {
            writeBatch.removeClosestTimestampBlockIndex(midnight);
            midnight += ONE_DAY_SECONDS;
        }

        /* Entries are going away, so anything we remembered about which
           midnights are present is no longer safe to rely on. */
        knownClosestTimestampMidnight.reset();

        logger(Logging::TRACE) << "deleted closest timestamp";
    }

    /*
     * This methods splits cache, upper part (ie blocks with indexes greater or equal to splitBlockIndex)
     * is copied to new BlockchainCache
     */
    std::unique_ptr<IBlockchainCache> DatabaseBlockchainCache::split(uint32_t splitBlockIndex)
    {
        /* Undoing blocks invalidates the bulk load memos wholesale, so close it
           rather than reason about which entries survive. Nothing does this
           during an import; it is here so nothing ever can. */
        endBulkLoad();

        assert(splitBlockIndex <= getTopBlockIndex());

        /* Splitting means undoing blocks, which needs the transaction records and
           spent key image lists that index-only heights never stored. The lite
           height is kept far enough below the top (MIN_LITE_FULL_BLOCK_DEPTH) that
           no honest reorg reaches here, so this is a corrupt or hostile chain
           rather than something to attempt and half finish. */
        if (isLiteIndexOnlyHeight(splitBlockIndex))
        {
            logger(Logging::ERROR) << "Refusing to split at index " << splitBlockIndex
                                   << ", below this lite node's full block height " << liteHeight
                                   << ". The data needed to undo those blocks was never stored.";

            throw std::runtime_error("Cannot split below the lite node height");
        }

        logger(Logging::DEBUGGING) << "split at index " << splitBlockIndex
                                   << " started, top block index: " << getTopBlockIndex();

        auto cache = blockchainCacheFactory.createBlockchainCache(currency, this, splitBlockIndex);

        using DeleteBlockInfo = std::tuple<uint32_t, Crypto::Hash, TransactionValidatorState, uint64_t>;
        std::vector<DeleteBlockInfo> deletingBlocks;

        BlockchainWriteBatch writeBatch;
        auto currentTop = getTopBlockIndex();
        for (uint32_t blockIndex = splitBlockIndex; blockIndex <= currentTop; ++blockIndex)
        {
            ExtendedPushedBlockInfo extendedInfo = getExtendedPushedBlockInfo(blockIndex);

            auto validatorState = extendedInfo.pushedBlockInfo.validatorState;
            logger(Logging::DEBUGGING) << "pushing block " << blockIndex << " to child segment";
            auto blockHash = pushBlockToAnotherCache(*cache, std::move(extendedInfo.pushedBlockInfo));

            deletingBlocks.emplace_back(blockIndex, blockHash, validatorState, extendedInfo.timestamp);
        }

        for (auto it = deletingBlocks.rbegin(); it != deletingBlocks.rend(); ++it)
        {
            auto blockIndex = std::get<0>(*it);
            auto blockHash = std::get<1>(*it);
            auto &validatorState = std::get<2>(*it);
            uint64_t timestamp = std::get<3>(*it);

            writeBatch.removeCachedBlock(blockHash, blockIndex).removeRawBlock(blockIndex);
            requestDeleteSpentOutputs(writeBatch, blockIndex, validatorState);
            requestRemoveTimestamp(writeBatch, timestamp, blockHash);
        }

        auto deletingTransactionHashes = requestTransactionHashesFromBlockIndex(splitBlockIndex);
        requestDeleteTransactions(writeBatch, deletingTransactionHashes);
        requestDeletePaymentIds(writeBatch, deletingTransactionHashes);

        std::vector<ExtendedTransactionInfo> extendedTransactions;
        if (!requestExtendedTransactionInfos(deletingTransactionHashes, database, extendedTransactions))
        {
            logger(Logging::ERROR) << "Error while split: failed to request extended transaction info";
            throw std::runtime_error("failed to request extended transaction info"); // TODO: make error codes
        }

        std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> keyIndexSplitBoundaries;
        for (const auto &transaction : extendedTransactions)
        {
            auto txkeyBoundaries = getMinGlobalIndexesByAmount(keyIndexesByAmount(transaction));
            mergeOutputsSplitBoundaries(keyIndexSplitBoundaries, txkeyBoundaries);
        }

        /* requestDeleteKeyOutputs winds the output counts back before the write
           that deletes the outputs - see pushBlock. */
        Tools::ScopeExit dropCountsUnlessCommitted([this]() { forgetUncommittedCounts(); });

        requestDeleteKeyOutputs(writeBatch, keyIndexSplitBoundaries);

        deleteClosestTimestampBlockIndex(writeBatch, splitBlockIndex);

        logger(Logging::DEBUGGING) << "Performing delete operations";
        // all data and indexes are now copied, no errors detected, can now erase data from database
        auto err = database.write(writeBatch);
        if (err)
        {
            logger(Logging::ERROR) << "split write failed, " << err.message();
            throw std::runtime_error(err.message());
        }

        dropCountsUnlessCommitted.cancel();

        cutTail(unitsCache, currentTop + 1 - splitBlockIndex);

        children.push_back(cache.get());
        logger(Logging::TRACE) << "Delete successfull";

        // invalidate top block index and hash
        topBlockIndex = std::nullopt;
        topBlockHash = std::nullopt;
        transactionsCount = std::nullopt;

        logger(Logging::DEBUGGING) << "split completed";
        // return new cache
        return cache;
    }

    void DatabaseBlockchainCache::rewind(const uint64_t height)
    {
        /* See split(): a rewind invalidates the bulk load memos. */
        endBulkLoad();

        /* Same reasoning as split(): the blocks below the lite height cannot be
           undone because what undoing them needs was never written. Checked
           before the height <= 1 shortcut, so a lite node cannot quietly wipe
           itself back to genesis either. */
        if (isLiteIndexOnlyHeight(static_cast<uint32_t>(height)))
        {
            logger(Logging::ERROR) << "Refusing to rewind to " << height
                                   << ", below this lite node's full block height " << liteHeight
                                   << ". The data needed to undo those blocks was never stored.";

            throw std::runtime_error("Cannot rewind below the lite node height");
        }

        /* 0 height, much much faster to just remove DB and recreate it than
         * remove everything. */
        if (height <= 1)
        {
            logger(Logging::TRACE) << "DatabaseBlockchainCache::rewind height=" << std::to_string(height) << " calling database.recreate()";
            database.recreate();
            return;
        }

        using DeleteBlockInfo = std::tuple<uint32_t, Crypto::Hash, TransactionValidatorState, uint64_t>;
        std::vector<DeleteBlockInfo> deletingBlocks;

        BlockchainWriteBatch writeBatch;
        auto currentTop = getTopBlockIndex();

        if (height >= currentTop)
        {
            return;
        }

        for (uint32_t blockIndex = height; blockIndex <= currentTop; ++blockIndex)
        {
            ExtendedPushedBlockInfo extendedInfo = getExtendedPushedBlockInfo(blockIndex);

            auto validatorState = extendedInfo.pushedBlockInfo.validatorState;

            // Compute the block hash directly from the raw bytes.  We only need the
            // hash to schedule the DB deletion; we do NOT need to push the block into
            // a full BlockchainCache (which would re-validate transactions and trip on
            // duplicate-tx or zero-difficulty anomalies in historical data).
            BlockTemplate blockTemplate;
            if (!fromBinaryArray(blockTemplate, extendedInfo.pushedBlockInfo.rawBlock.block))
            {
                throw std::runtime_error(
                    "DatabaseBlockchainCache::rewind: failed to deserialize block at index "
                    + std::to_string(blockIndex));
            }
            Crypto::Hash blockHash = CachedBlock(blockTemplate).getBlockHash();

            logger(Logging::DEBUGGING) << "scheduling block " << blockIndex << " for deletion";
            deletingBlocks.emplace_back(blockIndex, blockHash, validatorState, extendedInfo.timestamp);
        }

        const auto blockHashes = getBlockHashes(height, currentTop - height);

        uint64_t blockIndex = height;

        for (const auto &hash : blockHashes)
        {
            writeBatch.removeCachedBlock(hash, blockIndex).removeRawBlock(blockIndex);
            blockIndex++;
            logger(Logging::DEBUGGING) << "Scheduling deletion of block " << blockIndex;
        }

        for (auto it = deletingBlocks.rbegin(); it != deletingBlocks.rend(); ++it)
        {
            auto blockIndex = std::get<0>(*it);
            auto blockHash = std::get<1>(*it);
            auto &validatorState = std::get<2>(*it);
            uint64_t timestamp = std::get<3>(*it);

            writeBatch.removeCachedBlock(blockHash, blockIndex).removeRawBlock(blockIndex);
            requestDeleteSpentOutputs(writeBatch, blockIndex, validatorState);
            requestRemoveTimestamp(writeBatch, timestamp, blockHash);
        }

        /* Get transaction hashes in blocks starting at height */
        auto deletingTransactionHashes = requestTransactionHashesFromBlockIndex(height);

        if (deletingTransactionHashes.size() > 0)
        {
            logger(Logging::DEBUGGING) << "Going to delete " << std::to_string(deletingTransactionHashes.size()) << " transaction(s)."; 
        }
        else
        {
            logger(Logging::DEBUGGING) << "There is no transaction from this height.";
        }
        
        /* Delete those transaction. */
        try {
            requestDeleteTransactions(writeBatch, deletingTransactionHashes);
        } catch (std::exception &e)
        {
            logger(Logging::ERROR) << "requestDeleteTransactions(writeBatch, deletingTransactionHashes): " << e.what();
        }

        /* Delete payment IDs for transaction hashes */
        try {
            requestDeletePaymentIds(writeBatch, deletingTransactionHashes);
        } catch (std::exception &e)
        {
            logger(Logging::ERROR) << "requestDeleteTransactions(writeBatch, deletingTransactionHashes): " << e.what();
        }

        /* Get extended transaction data */
        std::vector<ExtendedTransactionInfo> extendedTransactions;
        if (!requestExtendedTransactionInfos(deletingTransactionHashes, database, extendedTransactions))
        {
            logger(Logging::ERROR) << "Error while rewinding: failed to request extended transaction info";
            throw std::runtime_error("Error while rewinding: Failed to request extended transaction info from database.");
        }

        std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> keyIndexSplitBoundaries;
        for (const auto &transaction : extendedTransactions)
        {
            auto txkeyBoundaries = getMinGlobalIndexesByAmount(keyIndexesByAmount(transaction));
            mergeOutputsSplitBoundaries(keyIndexSplitBoundaries, txkeyBoundaries);
        }

        /* As in split(): the counts are wound back ahead of the write. */
        Tools::ScopeExit dropCountsUnlessCommitted([this]() { forgetUncommittedCounts(); });

        /* Remove outputs for transactions */
        requestDeleteKeyOutputs(writeBatch, keyIndexSplitBoundaries);

        deleteClosestTimestampBlockIndex(writeBatch, height);

        logger(Logging::DEBUGGING) << "Performing delete operations";

        // all data and indexes are now copied, no errors detected, can now erase data from database
        auto err = database.write(writeBatch);

        if (err)
        {
            logger(Logging::ERROR) << "split write failed, " << err.message();
            throw std::runtime_error(err.message());
        }

        dropCountsUnlessCommitted.cancel();

        /* Remove cached blocks */
        cutTail(unitsCache, currentTop + 1 - height);
        logger(Logging::TRACE) << "Delete successful";

        // invalidate top block index and hash
        topBlockIndex = std::nullopt;
        topBlockHash = std::nullopt;
        transactionsCount = std::nullopt;
    }

    // returns hash of pushed block
    Crypto::Hash
        DatabaseBlockchainCache::pushBlockToAnotherCache(IBlockchainCache &segment, PushedBlockInfo &&pushedBlockInfo)
    {
        BlockTemplate block;
        bool br = fromBinaryArray(block, pushedBlockInfo.rawBlock.block);
        if (br)
        {
        }
        assert(br);

        std::vector<CachedTransaction> transactions;
        bool tr = Utils::restoreCachedTransactions(pushedBlockInfo.rawBlock.transactions, transactions);
        if (tr)
        {
        }
        assert(tr);

        CachedBlock cachedBlock(block);
        segment.pushBlock(
            cachedBlock,
            transactions,
            pushedBlockInfo.validatorState,
            pushedBlockInfo.blockSize,
            pushedBlockInfo.generatedCoins,
            pushedBlockInfo.blockDifficulty,
            std::move(pushedBlockInfo.rawBlock));

        return cachedBlock.getBlockHash();
    }

    std::vector<Crypto::Hash> DatabaseBlockchainCache::requestTransactionHashesFromBlockIndex(uint32_t splitBlockIndex)
    {
        logger(Logging::DEBUGGING) << "Requesting transaction hashes starting from block index " << splitBlockIndex;

        BlockchainReadBatch readBatch;
        for (uint32_t blockIndex = splitBlockIndex; blockIndex <= getTopBlockIndex(); ++blockIndex)
        {
            readBatch.requestTransactionHashesByBlock(blockIndex);
        }

        std::vector<Crypto::Hash> transactionHashes;

        auto dbResult = readDatabase(readBatch);
        for (const auto &kv : dbResult.getTransactionHashesByBlocks())
        {
            for (const auto &hash : kv.second)
            {
                transactionHashes.emplace_back(hash);
            }
        }

        return transactionHashes;
    }

    void DatabaseBlockchainCache::requestDeleteTransactions(
        BlockchainWriteBatch &writeBatch,
        const std::vector<Crypto::Hash> &transactionHashes)
    {
        for (const auto &hash : transactionHashes)
        {
            assert(getCachedTransactionsCount() > 0);
            writeBatch.removeCachedTransaction(hash, getCachedTransactionsCount() - 1);
            transactionsCount = *transactionsCount - 1;
        }
    }

    void DatabaseBlockchainCache::requestDeletePaymentIds(
        BlockchainWriteBatch &writeBatch,
        const std::vector<Crypto::Hash> &transactionHashes)
    {
        std::unordered_map<Crypto::Hash, size_t> paymentCounts;

        for (const auto &hash : transactionHashes)
        {
            Crypto::Hash paymentId;
            if (!requestPaymentId(database, hash, paymentId))
            {
                continue;
            }

            paymentCounts[paymentId] += 1;
        }

        for (const auto &kv : paymentCounts)
        {
            requestDeletePaymentId(writeBatch, kv.first, kv.second);
        }
    }

    void DatabaseBlockchainCache::requestDeletePaymentId(
        BlockchainWriteBatch &writeBatch,
        const Crypto::Hash &paymentId,
        size_t toDelete)
    {
        size_t count = requestPaymentIdTransactionsCount(database, paymentId);
        assert(count > 0);
        assert(count >= toDelete);

        logger(Logging::DEBUGGING) << "Deleting last " << toDelete << " transaction hashes of payment id " << paymentId;
        writeBatch.removePaymentId(paymentId, static_cast<uint32_t>(count - toDelete));
    }

    void DatabaseBlockchainCache::requestDeleteSpentOutputs(
        BlockchainWriteBatch &writeBatch,
        uint32_t blockIndex,
        const TransactionValidatorState &spentOutputs)
    {
        logger(Logging::DEBUGGING) << "Deleting spent outputs for block index " << blockIndex;

        std::vector<Crypto::KeyImage> spentKeys(spentOutputs.spentKeyImages.begin(), spentOutputs.spentKeyImages.end());

        writeBatch.removeSpentKeyImages(blockIndex, spentKeys);
    }

    void DatabaseBlockchainCache::requestDeleteKeyOutputs(
        BlockchainWriteBatch &writeBatch,
        const std::map<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex> &boundaries)
    {
        if (boundaries.empty())
        {
            // hardly possible
            logger(Logging::DEBUGGING) << "DatabaseBlockchainCache::requestDeleteKeyOutputs: No key output amounts...";
            return;
        }

        BlockchainReadBatch readBatch;
        for (auto kv : boundaries)
        {
            readBatch.requestKeyOutputGlobalIndexesCountForAmount(kv.first);
        }

        std::unordered_map<IBlockchainCache::Amount, uint32_t> amountCounts =
            readDatabase(readBatch).getKeyOutputGlobalIndexesCountForAmounts();
        assert(amountCounts.size() == boundaries.size());

        for (const auto &kv : amountCounts)
        {
            auto it = boundaries.find(
                kv.first); // can't be equal end() since assert(amountCounts.size() == boundaries.size())
            requestDeleteKeyOutputsAmount(writeBatch, kv.first, it->second, kv.second);
        }
    }

    void DatabaseBlockchainCache::requestDeleteKeyOutputsAmount(
        BlockchainWriteBatch &writeBatch,
        IBlockchainCache::Amount amount,
        IBlockchainCache::GlobalOutputIndex boundary,
        uint32_t outputsCount)
    {
        logger(Logging::DEBUGGING) << "Requesting delete for key output amount " << amount
                                   << " starting from global index " << boundary << " to " << (outputsCount - 1);

        writeBatch.insertKeyOutputCountForAmount(amount, boundary);
        for (GlobalOutputIndex index = boundary; index < outputsCount; ++index)
        {
            writeBatch.removeKeyOutputInfo(amount, index);
        }

        updateKeyOutputCount(amount, boundary - outputsCount);
    }

    void DatabaseBlockchainCache::requestRemoveTimestamp(
        BlockchainWriteBatch &batch,
        uint64_t timestamp,
        const Crypto::Hash &blockHash)
    {
        auto readBatch = BlockchainReadBatch().requestBlockHashesByTimestamp(timestamp);
        auto result = readDatabase(readBatch);

        if (result.getBlockHashesByTimestamp().count(timestamp) == 0)
        {
            return;
        }

        auto indexes = result.getBlockHashesByTimestamp().at(timestamp);
        auto it = std::find(indexes.begin(), indexes.end(), blockHash);
        indexes.erase(it);

        if (indexes.empty())
        {
            logger(Logging::DEBUGGING) << "Deleting timestamp " << timestamp;
            batch.removeTimestamp(timestamp);
        }
        else
        {
            logger(Logging::DEBUGGING) << "Deleting block hash " << blockHash << " from timestamp " << timestamp;
            batch.insertTimestamp(timestamp, indexes);
        }
    }

    void DatabaseBlockchainCache::pushTransaction(
        const CachedTransaction &cachedTransaction,
        uint32_t blockIndex,
        uint16_t transactionBlockIndex,
        BlockchainWriteBatch &batch)
    {
        logger(Logging::DEBUGGING) << "push transaction with hash " << cachedTransaction.getTransactionHash();
        const auto &tx = cachedTransaction.getTransaction();

        ExtendedTransactionInfo transactionCacheInfo;
        transactionCacheInfo.blockIndex = blockIndex;
        transactionCacheInfo.transactionIndex = transactionBlockIndex;
        transactionCacheInfo.transactionHash = cachedTransaction.getTransactionHash();
        transactionCacheInfo.unlockTime = tx.unlockTime;
        transactionCacheInfo.transactionPublicKey = getTransactionPublicKeyFromExtra(tx.extra);

        assert(tx.outputs.size() <= std::numeric_limits<uint16_t>::max());

        transactionCacheInfo.globalIndexes.reserve(tx.outputs.size());
        transactionCacheInfo.outputs.reserve(tx.outputs.size());
        transactionCacheInfo.outputAmounts.reserve(tx.outputs.size());
        transactionCacheInfo.keyInputs.reserve(tx.inputs.size());
        auto outputCount = 0;

        /* Which amounts this transaction added outputs to. Their running counts
           have to be rewritten; the outputs themselves went into the key output
           info records above. */
        std::set<Amount> touchedAmounts;

        std::set<Amount> newKeyAmounts;

        /* KeyOutputInfo::transactionHash is written as zeroes at every height. It
           has exactly one consumer in the tree: extractKeyOtputReferences, reached
           only from Core::getTransactionDetails to answer which transaction a ring
           member came from. Ring verification (extractKeyOutputKeys) and decoy
           serving (getRandomOutsByAmount) read publicKey and unlockTime and
           nothing else.

           That is 32 bytes of high entropy per key output - about 2.5 GB on a
           mainnet sized chain, and the one part of the table a compressor cannot
           help with - to answer an explorer question that blockIndex and
           outputIndex already answer: extractKeyOtputReferences finds the
           transaction through the block's transaction records instead. Zeroed
           rather than removed, so the record layout and the schema version stay
           as they are and databases written with the real hash still read. */
        for (auto &output : tx.outputs)
        {
            transactionCacheInfo.outputs.push_back(output.target);
            transactionCacheInfo.outputAmounts.push_back(output.amount);

            PackedOutIndex poi;
            poi.blockIndex = blockIndex;
            poi.transactionIndex = transactionBlockIndex;
            poi.outputIndex = outputCount++;

            if (std::holds_alternative<KeyOutput>(output.target))
            {
                touchedAmounts.insert(output.amount);
                auto outputCountForAmount = updateKeyOutputCount(output.amount, 1);
                if (outputCountForAmount == 1)
                {
                    newKeyAmounts.insert(output.amount);
                }

                assert(outputCountForAmount > 0);
                auto globalIndex = outputCountForAmount - 1;
                /* amountToKeyIndexes is left empty: it was globalIndexes again,
                   grouped by amount, and keyIndexesByAmount rebuilds it. */
                transactionCacheInfo.globalIndexes.push_back(globalIndex);

                KeyOutputInfo outputInfo;
                outputInfo.publicKey = std::get<KeyOutput>(output.target).key;
                outputInfo.transactionHash = Crypto::Hash {};
                outputInfo.unlockTime = transactionCacheInfo.unlockTime;
                outputInfo.outputIndex = poi.outputIndex;
                outputInfo.blockIndex = blockIndex;

                batch.insertKeyOutputInfo(output.amount, globalIndex, outputInfo);
            }
        }

        for (const auto &input : tx.inputs)
        {
            if (std::holds_alternative<KeyInput>(input))
            {
                transactionCacheInfo.keyInputs.push_back(std::get<KeyInput>(input));
            }
        }

        for (const auto amount : touchedAmounts)
        {
            batch.insertKeyOutputCountForAmount(amount, updateKeyOutputCount(amount, 0)); // Size already updated.
        }

        if (!newKeyAmounts.empty())
        {
            assert(keyOutputAmountsCount.has_value());
            batch.insertKeyOutputAmounts(newKeyAmounts, *keyOutputAmountsCount);
        }

        /* Below a lite node's lite height the transaction record and the payment
           id index are dropped. Everything consensus needs from this transaction
           has already gone into the batch above - the key output info, the per
           amount global indexes and the amount list - and those are what ring
           member resolution and decoy selection read. What is lost is the ability
           to rescan or explore those heights. See LITENODE.md. */
        if (isLiteIndexOnlyHeight(blockIndex))
        {
            /* Still count it, or the chain wide transaction total would only
               cover the blocks stored in full. */
            batch.insertTransactionCount(getCachedTransactionsCount() + 1);
            transactionsCount = *transactionsCount + 1;

            logger(Logging::DEBUGGING) << "push transaction with hash "
                                       << cachedTransaction.getTransactionHash() << " completed (index only)";
            return;
        }

        /* Persist payment ID text for wallet sync output (supports both short and long). */
        transactionCacheInfo.paymentId = Utilities::getPaymentIDFromExtra(cachedTransaction.getTransaction().extra);

        Crypto::Hash paymentId;
        if (getPaymentIdFromTxExtra(cachedTransaction.getTransaction().extra, paymentId))
        {
            insertPaymentId(batch, cachedTransaction.getTransactionHash(), paymentId);
        }

        batch.insertCachedTransaction(transactionCacheInfo, getCachedTransactionsCount() + 1);
        transactionsCount = *transactionsCount + 1;
        logger(Logging::DEBUGGING) << "push transaction with hash " << cachedTransaction.getTransactionHash()
                                   << " finished";
    }

    uint32_t DatabaseBlockchainCache::updateKeyOutputCount(Amount amount, int32_t diff) const
    {
        auto it = keyOutputCountsForAmounts.find(amount);
        if (it == keyOutputCountsForAmounts.end())
        {
            logger(Logging::TRACE) << "updateKeyOutputCount: failed to found key for amount " << std::to_string(amount) << ", request database";

            BlockchainReadBatch batch;
            auto result = readDatabase(batch.requestKeyOutputGlobalIndexesCountForAmount(amount));
            auto found = result.getKeyOutputGlobalIndexesCountForAmounts().find(amount);
            auto val = found != result.getKeyOutputGlobalIndexesCountForAmounts().end() ? found->second : 0;
            it = keyOutputCountsForAmounts.insert({amount, val}).first;
            logger(Logging::TRACE) << "updateKeyOutputCount: database replied: amount " << amount << " value " << val;

            if (val == 0)
            {
                if (!keyOutputAmountsCount)
                {
                    auto result = readDatabase(batch.requestKeyOutputAmountsCount());
                    keyOutputAmountsCount = result.getKeyOutputAmountsCount();
                }

                keyOutputAmountsCount = *keyOutputAmountsCount + 1;
            }
        }
        else if (!keyOutputAmountsCount)
        {
            auto result = readDatabase(BlockchainReadBatch().requestKeyOutputAmountsCount());
            keyOutputAmountsCount = result.getKeyOutputAmountsCount();
        }

        it->second += diff;
        assert(it->second >= 0);
        return it->second;
    }

    void DatabaseBlockchainCache::forgetUncommittedCounts() const
    {
        keyOutputCountsForAmounts.clear();
        keyOutputAmountsCount = std::nullopt;
        transactionsCount = std::nullopt;
    }

    void DatabaseBlockchainCache::insertPaymentId(
        BlockchainWriteBatch &batch,
        const Crypto::Hash &transactionHash,
        const Crypto::Hash &paymentId)
    {
        uint32_t count = 0;

        const auto memo = bulkPaymentIdCounts.find(paymentId);

        if (memo != bulkPaymentIdCounts.end())
        {
            count = memo->second;
        }
        /* A miss on an authoritative memo means this payment id has not been
           seen at all, so there is nothing to read. Otherwise ask the database -
           readDatabase flushes any pending bulk batch first, so the count it
           returns includes the blocks still buffered. */
        else if (!bulkMemosAuthoritative || bulkPaymentIdsHaveEvicted)
        {
            BlockchainReadBatch readBatch;

            auto readResult = readDatabase(readBatch.requestTransactionCountByPaymentId(paymentId));

            if (readResult.getTransactionCountByPaymentIds().count(paymentId) != 0)
            {
                count = readResult.getTransactionCountByPaymentIds().at(paymentId);
            }
        }

        count += 1;

        batch.insertPaymentId(transactionHash, paymentId, count);

        if (bulkBatchBlockLimit != 0)
        {
            rememberBulkPaymentIdCount(paymentId, count);
        }
    }

    void DatabaseBlockchainCache::insertBlockTimestamp(
        BlockchainWriteBatch &batch,
        uint64_t timestamp,
        const Crypto::Hash &blockHash)
    {
        std::vector<Crypto::Hash> blockHashes;

        const auto memo = bulkTimestamps.find(timestamp);

        /* Whether a memo miss settles the question. Only during an authoritative
           bulk load, and then only for a timestamp above everything the memo has
           evicted - anything written is either still remembered or was evicted,
           and every eviction is at or below that mark. Block timestamps climb,
           so this holds for effectively every block and removes what is
           otherwise a database read per block. */
        const bool missIsConclusive = bulkMemosAuthoritative
            && (!bulkTimestampsHaveEvicted || timestamp > bulkTimestampsHighestEvicted);

        if (memo != bulkTimestamps.end())
        {
            blockHashes = memo->second;
        }
        else if (!missIsConclusive)
        {
            BlockchainReadBatch readBatch;
            readBatch.requestBlockHashesByTimestamp(timestamp);

            /* readDatabase flushes any pending bulk batch first, so this sees
               the blocks still buffered as well as those on disk. */
            auto readResult = readDatabase(readBatch);

            if (readResult.getBlockHashesByTimestamp().count(timestamp) != 0)
            {
                blockHashes = readResult.getBlockHashesByTimestamp().at(timestamp);
            }
        }

        blockHashes.emplace_back(blockHash);

        batch.insertTimestamp(timestamp, blockHashes);

        if (bulkBatchBlockLimit != 0)
        {
            rememberBulkTimestamp(timestamp, blockHashes);
        }
    }

    void DatabaseBlockchainCache::pushBlock(
        const CachedBlock &cachedBlock,
        const std::vector<CachedTransaction> &cachedTransactions,
        const TransactionValidatorState &validatorState,
        size_t blockSize,
        uint64_t generatedCoins,
        uint64_t blockDifficulty,
        RawBlock &&rawBlock)
    {
        BlockchainWriteBatch batch;
        logger(Logging::DEBUGGING) << "push block with hash " << cachedBlock.getBlockHash() << ", and "
                                   << cachedTransactions.size() + 1 << " transactions"; //+1 for base transaction

        auto lastBlockInfo = getTopBlockInfo();
        auto cumulativeDifficulty = lastBlockInfo.cumulativeDifficulty + blockDifficulty;
        auto alreadyGeneratedCoins = lastBlockInfo.alreadyGeneratedCoins + generatedCoins;
        auto alreadyGeneratedTransactions = lastBlockInfo.alreadyGeneratedTransactions + cachedTransactions.size() + 1;

        CachedBlockInfo blockInfo;
        blockInfo.blockHash = cachedBlock.getBlockHash();
        blockInfo.alreadyGeneratedCoins = alreadyGeneratedCoins;
        blockInfo.alreadyGeneratedTransactions = alreadyGeneratedTransactions;
        blockInfo.cumulativeDifficulty = cumulativeDifficulty;
        blockInfo.blockSize = static_cast<uint32_t>(blockSize);
        blockInfo.timestamp = cachedBlock.getBlock().timestamp;

        /* Below a lite node's lite height only the indexes that later blocks
           actually read are kept: the key image -> block index entries, the key
           output info and per amount counts written by pushTransaction, and the
           block info itself. The block body and its transaction hash list go.
           See LITENODE.md. */
        const bool indexOnly = isLiteIndexOnlyHeight(getTopBlockIndex() + 1);

        batch.insertSpentKeyImages(getTopBlockIndex() + 1, validatorState.spentKeyImages);

        auto txHashes = cachedBlock.getBlock().transactionHashes;
        auto baseTransaction = cachedBlock.getBlock().baseTransaction;
        auto cachedBaseTransaction = CachedTransaction {std::move(baseTransaction)};

        // base transaction's hash is always the first one in index for this block
        txHashes.insert(txHashes.begin(), cachedBaseTransaction.getTransactionHash());

        batch.insertCachedBlock(
            blockInfo, getTopBlockIndex() + 1, indexOnly ? std::vector<Crypto::Hash> {} : txHashes);

        if (!indexOnly)
        {
            batch.insertRawBlock(getTopBlockIndex() + 1, std::move(rawBlock));
        }

        /* pushTransaction moves the per amount output counts on in memory, ahead
           of the write below. If the block then does not make it into the
           database they must not stay moved on: the block would be numbered
           again past the gap when it arrives next, every later output of those
           amounts stored at the wrong global index, and every ring naming one
           failing on this node alone - a node stuck on a block the rest of the
           network accepted, curable only by a resync. So unless the block is
           committed the counts are dropped and read back from the database. */
        Tools::ScopeExit dropCountsUnlessCommitted([this]() { forgetUncommittedCounts(); });

        auto transactionIndex = 0;
        pushTransaction(cachedBaseTransaction, getTopBlockIndex() + 1, transactionIndex++, batch);

        for (const auto &transaction : cachedTransactions)
        {
            pushTransaction(transaction, getTopBlockIndex() + 1, transactionIndex++, batch);
        }

        const uint64_t blockMidnight = roundToMidnight(cachedBlock.getBlock().timestamp);

        /* Only one entry exists per midnight, so once we have established that
           this day is present every further block of that day can skip the
           lookup. Blocks arrive in time order during a sync, which makes this
           roughly one read per day instead of one per block. */
        /* The timestamp indexes exist to answer "which height was this date",
           which is how a wallet starts a scan from a date. A lite node cannot
           serve a scan that starts below its lite height at all, so these are
           dead weight down there. */
        if (!indexOnly && knownClosestTimestampMidnight != blockMidnight)
        {
            /* One of the few reads that goes to the database without passing
               through readDatabase, so it has to flush for itself. Block
               timestamps are only nearly ordered, and a run that crosses back
               over a midnight would otherwise not see the entry it wrote for
               that day still sitting in the pending batch, and would write a
               second one naming a later block as the day's first. */
            flushBulkBatch();

            auto closestBlockIndexDb = requestClosestBlockIndexByTimestamp(blockMidnight, database);
            if (!closestBlockIndexDb.second)
            {
                logger(Logging::ERROR) << "push block " << cachedBlock.getBlockHash()
                                       << " request closest block index by timestamp failed";
                throw std::runtime_error("Couldn't get closest to timestamp block index");
            }

            if (!closestBlockIndexDb.first)
            {
                batch.insertClosestTimestampBlockIndex(blockMidnight, getTopBlockIndex() + 1);
            }
        }

        if (!indexOnly)
        {
            insertBlockTimestamp(batch, cachedBlock.getBlock().timestamp, cachedBlock.getBlockHash());
        }

        const bool durable = shouldSyncBlockWrite(getTopBlockIndex() + 1, cachedBlock.getBlock().timestamp);

        if (bulkBatchBlockLimit != 0)
        {
            /* Handed over whole, and only here at the end.

               readDatabase flushes the pending batch, and one of the lookups
               above can still reach it - so the block being built must not be
               in that batch yet. A flush that cut a block in half would put the
               chain's top index on disk without the block it names, which is
               the one thing an atomic per block write exists to prevent. */
            bulkBatch.append(std::move(batch));

            bulkBatchNeedsSync = bulkBatchNeedsSync || durable;
            bulkBatchBlocks++;

            if (bulkBatchBlocks >= bulkBatchBlockLimit)
            {
                flushBulkBatch();
            }
        }
        else
        {
            auto res = database.write(batch, durable);
            if (res)
            {
                logger(Logging::ERROR) << "push block " << cachedBlock.getBlockHash()
                                       << " write failed: " << res.message();
                throw std::runtime_error(res.message());
            }
        }

        /* Committed - or, under a bulk load, handed to a batch that is written
           or lost whole, and whose loss ends the import. */
        dropCountsUnlessCommitted.cancel();

        topBlockIndex = *topBlockIndex + 1;
        topBlockHash = cachedBlock.getBlockHash();
        logger(Logging::DEBUGGING) << "push block " << cachedBlock.getBlockHash() << " completed";

        unitsCache.push_back(blockInfo);
        if (unitsCache.size() > unitsCacheSize)
        {
            unitsCache.pop_front();
        }

        /* Set only now the write has gone through - or, under a bulk load, now
           the batch that carries it has been handed over and can only be
           written or lost whole - so a failed push cannot leave us believing in
           an entry that was never committed. Index only heights never wrote
           one, so they must not claim the day is covered either: the lite
           height can fall mid day, and the first full block after it would
           otherwise skip the lookup and leave that day with no closest
           timestamp entry at all. */
        if (!indexOnly)
        {
            knownClosestTimestampMidnight = blockMidnight;
        }
    }

    PushedBlockInfo DatabaseBlockchainCache::getPushedBlockInfo(uint32_t blockIndex) const
    {
        return getExtendedPushedBlockInfo(blockIndex).pushedBlockInfo;
    }

    bool DatabaseBlockchainCache::checkIfSpent(const Crypto::KeyImage &keyImage, uint32_t blockIndex) const
    {
        auto batch = BlockchainReadBatch().requestBlockIndexBySpentKeyImage(keyImage);
        auto res = database.readThreadSafe(batch);

        if (res)
        {
            logger(Logging::ERROR) << "checkIfSpent failed, request to database failed: " << res.message();
            return false;
        }

        auto readResult = batch.extractResult();
        auto it = readResult.getBlockIndexesBySpentKeyImages().find(keyImage);

        return it != readResult.getBlockIndexesBySpentKeyImages().end() && it->second <= blockIndex;
    }

    bool DatabaseBlockchainCache::checkIfSpent(const Crypto::KeyImage &keyImage) const
    {
        return checkIfSpent(keyImage, getTopBlockIndex());
    }

    bool DatabaseBlockchainCache::isTransactionSpendTimeUnlocked(uint64_t unlockTime) const
    {
        return isTransactionSpendTimeUnlocked(unlockTime, getTopBlockIndex());
    }

    bool DatabaseBlockchainCache::isTransactionSpendTimeUnlocked(uint64_t unlockTime, uint32_t blockIndex) const
    {
        if (unlockTime < currency.maxBlockHeight())
        {
            // interpret as block index
            return blockIndex + currency.lockedTxAllowedDeltaBlocks() >= unlockTime;
        }

        if (blockIndex >= CryptoNote::parameters::TRANSACTION_INPUT_BLOCKTIME_VALIDATION_HEIGHT)
        {
            /* Get the last block timestamp from an existing method call */
            const std::vector<uint64_t> lastBlockTimestamps = getLastTimestamps(1);

            /* Pop the last timestamp off the vector */
            const uint64_t lastBlockTimestamp = lastBlockTimestamps.at(0);

            /* Compare our delta seconds plus our last time stamp against the unlock time */
            return lastBlockTimestamp + currency.lockedTxAllowedDeltaSeconds() >= unlockTime;
        }

        // interpret as time
        return static_cast<uint64_t>(time(nullptr)) + currency.lockedTxAllowedDeltaSeconds() >= unlockTime;
    }

    ExtractOutputKeysResult DatabaseBlockchainCache::extractKeyOutputKeys(
        uint64_t amount,
        Common::ArrayView<uint32_t> globalIndexes,
        std::vector<Crypto::PublicKey> &publicKeys) const
    {
        return extractKeyOutputKeys(amount, getTopBlockIndex(), globalIndexes, publicKeys);
    }

    ExtractOutputKeysResult DatabaseBlockchainCache::extractKeyOutputKeys(
        uint64_t amount,
        uint32_t blockIndex,
        Common::ArrayView<uint32_t> globalIndexes,
        std::vector<Crypto::PublicKey> &publicKeys) const
    {
        return extractKeyOutputs(
            amount,
            blockIndex,
            globalIndexes,
            [this, &publicKeys, blockIndex](
                const CachedTransactionInfo &info, PackedOutIndex index, uint32_t globalIndex) {
                if (!isTransactionSpendTimeUnlocked(info.unlockTime, blockIndex))
                {
                    logger(Logging::DEBUGGING) << "extractKeyOutputKeys: output " << globalIndex << " is locked";
                    return ExtractOutputKeysResult::OUTPUT_LOCKED;
                }

                auto &output = info.outputs[index.outputIndex];
                assert(std::holds_alternative<KeyOutput>(output));
                publicKeys.push_back(std::get<KeyOutput>(output).key);

                return ExtractOutputKeysResult::SUCCESS;
            });
    }

    ExtractOutputKeysResult DatabaseBlockchainCache::extractKeyOtputReferences(
        uint64_t amount,
        Common::ArrayView<uint32_t> globalIndexes,
        std::vector<std::pair<Crypto::Hash, size_t>> &outputReferences) const
    {
        BlockchainReadBatch batch;
        for (const auto globalIndex : globalIndexes)
        {
            batch.requestKeyOutputInfo(amount, globalIndex);
        }

        const auto result = readDatabase(batch).getKeyOutputInfo();

        std::map<GlobalOutputIndex, KeyOutputInfo> outputs;
        for (const auto &kv : result)
        {
            outputs.emplace(kv.first.second, kv.second);
        }

        /* KeyOutputInfo no longer carries the hash of the transaction that
           created the output - see pushTransaction. Databases written before
           that still have it; otherwise it is found the long way, which is fine
           for the one explorer answer that asks: the output's block lists its
           transactions, and the one whose output at outputIndex is this key is
           the one. Below a lite node's lite height neither list is stored, and
           the hash stays zero as it always has there. */
        std::set<uint32_t> blocksToSearch;
        for (const auto &kv : outputs)
        {
            if (kv.second.transactionHash == Crypto::Hash {})
            {
                blocksToSearch.insert(kv.second.blockIndex);
            }
        }

        std::unordered_map<uint32_t, std::vector<Crypto::Hash>> hashesByBlock;
        std::unordered_map<Crypto::Hash, ExtendedTransactionInfo> transactions;

        if (!blocksToSearch.empty())
        {
            BlockchainReadBatch hashesBatch;
            for (const auto blockIndex : blocksToSearch)
            {
                hashesBatch.requestTransactionHashesByBlock(blockIndex);
            }

            hashesByBlock = readDatabase(hashesBatch).getTransactionHashesByBlocks();

            BlockchainReadBatch transactionsBatch;
            bool haveTransactions = false;
            for (const auto &kv : hashesByBlock)
            {
                for (const auto &hash : kv.second)
                {
                    transactionsBatch.requestCachedTransaction(hash);
                    haveTransactions = true;
                }
            }

            if (haveTransactions)
            {
                transactions = readDatabase(transactionsBatch).getCachedTransactions();
            }
        }

        for (const auto &[globalIndex, info] : outputs)
        {
            Crypto::Hash transactionHash = info.transactionHash;

            const auto hashesIt = transactionHash == Crypto::Hash {} ? hashesByBlock.find(info.blockIndex)
                                                                     : hashesByBlock.end();

            if (hashesIt != hashesByBlock.end())
            {
                for (const auto &hash : hashesIt->second)
                {
                    const auto txIt = transactions.find(hash);

                    if (txIt == transactions.end())
                    {
                        continue;
                    }

                    const auto &tx = txIt->second;

                    if (info.outputIndex < tx.outputs.size() && info.outputIndex < tx.outputAmounts.size()
                        && tx.outputAmounts[info.outputIndex] == amount
                        && std::holds_alternative<KeyOutput>(tx.outputs[info.outputIndex])
                        && std::get<KeyOutput>(tx.outputs[info.outputIndex]).key == info.publicKey)
                    {
                        transactionHash = hash;
                        break;
                    }
                }
            }

            outputReferences.push_back(std::make_pair(transactionHash, info.outputIndex));
        }

        return ExtractOutputKeysResult::SUCCESS;
    }

    std::optional<uint32_t> DatabaseBlockchainCache::readLastBlockIndex() const
    {
        /* Reads the database directly rather than through readDatabase, so
           it has to do readDatabase's job of not reading around a bulk
           load's buffered blocks. In practice this branch is taken once,
           before any of them exist. */
        flushBulkBatch();

        auto batch = BlockchainReadBatch().requestLastBlockIndex();
        auto result = database.read(batch);

        if (result)
        {
            logger(Logging::ERROR) << "Failed to read top block index from database";
            throw std::system_error(result);
        }

        const auto [index, found] = batch.extractResult().getLastBlockIndex();
        if (!found)
        {
            logger(Logging::TRACE) << "Top block index does not exist in database";
            return std::nullopt;
        }
        return index;
    }

    uint32_t DatabaseBlockchainCache::getTopBlockIndex() const
    {
        if (!topBlockIndex)
        {
            topBlockIndex = readLastBlockIndex().value_or(0);
        }

        return *topBlockIndex;
    }

    uint8_t DatabaseBlockchainCache::getBlockMajorVersionForHeight(uint32_t height) const
    {
        UpgradeManager upgradeManager;
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_2, currency.upgradeHeight(BLOCK_MAJOR_VERSION_2));
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_3, currency.upgradeHeight(BLOCK_MAJOR_VERSION_3));
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_4, currency.upgradeHeight(BLOCK_MAJOR_VERSION_4));
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_5, currency.upgradeHeight(BLOCK_MAJOR_VERSION_5));
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_6, currency.upgradeHeight(BLOCK_MAJOR_VERSION_6));
        upgradeManager.addMajorBlockVersion(BLOCK_MAJOR_VERSION_7, currency.upgradeHeight(BLOCK_MAJOR_VERSION_7));
        return upgradeManager.getBlockMajorVersion(height);
    }

    uint64_t DatabaseBlockchainCache::getCachedTransactionsCount() const
    {
        if (!transactionsCount)
        {
            /* Direct read, so it flushes for itself - see getTopBlockIndex. */
            flushBulkBatch();

            auto batch = BlockchainReadBatch().requestTransactionsCount();
            auto result = database.read(batch);

            if (result)
            {
                logger(Logging::ERROR) << "Failed to read transactions count from database";
                throw std::system_error(result);
            }

            auto readResult = batch.extractResult();
            if (!readResult.getTransactionsCount().second)
            {
                logger(Logging::TRACE) << "Transactions count does not exist in database";
                transactionsCount = 0;
            }
            else
            {
                transactionsCount = readResult.getTransactionsCount().first;
            }
        }

        return *transactionsCount;
    }

    const Crypto::Hash &DatabaseBlockchainCache::getTopBlockHash() const
    {
        if (!topBlockHash)
        {
            auto batch = BlockchainReadBatch().requestCachedBlock(getTopBlockIndex());
            auto result = readDatabase(batch);
            topBlockHash = result.getCachedBlocks().at(getTopBlockIndex()).blockHash;
        }
        return *topBlockHash;
    }

    uint32_t DatabaseBlockchainCache::getBlockCount() const
    {
        return getTopBlockIndex() + 1;
    }

    bool DatabaseBlockchainCache::hasBlock(const Crypto::Hash &blockHash) const
    {
        auto batch = BlockchainReadBatch().requestBlockIndexByBlockHash(blockHash);
        auto result = database.read(batch);
        return !result && batch.extractResult().getBlockIndexesByBlockHashes().count(blockHash);
    }

    uint32_t DatabaseBlockchainCache::getBlockIndex(const Crypto::Hash &blockHash) const
    {
        if (blockHash == getTopBlockHash())
        {
            return getTopBlockIndex();
        }

        auto batch = BlockchainReadBatch().requestBlockIndexByBlockHash(blockHash);
        auto result = readDatabase(batch);
        const auto &indexes = result.getBlockIndexesByBlockHashes();
        auto it = indexes.find(blockHash);
        if (it == indexes.end())
        {
            throw std::runtime_error("Block index not found in database for given hash");
        }
        return it->second;
    }

    bool DatabaseBlockchainCache::hasTransaction(const Crypto::Hash &transactionHash) const
    {
        auto batch = BlockchainReadBatch().requestCachedTransaction(transactionHash);
        auto result = database.read(batch);
        return !result && batch.extractResult().getCachedTransactions().count(transactionHash);
    }

    std::vector<uint64_t> DatabaseBlockchainCache::getLastTimestamps(size_t count) const
    {
        return getLastTimestamps(count, getTopBlockIndex(), UseGenesis {true});
    }

    std::vector<uint64_t>
        DatabaseBlockchainCache::getLastTimestamps(size_t count, uint32_t blockIndex, UseGenesis useGenesis) const
    {
        return getLastUnits(count, blockIndex, useGenesis, [](const CachedBlockInfo &inf) { return inf.timestamp; });
    }

    std::vector<uint64_t> DatabaseBlockchainCache::getLastBlocksSizes(size_t count) const
    {
        return getLastBlocksSizes(count, getTopBlockIndex(), UseGenesis {true});
    }

    std::vector<uint64_t>
        DatabaseBlockchainCache::getLastBlocksSizes(size_t count, uint32_t blockIndex, UseGenesis useGenesis) const
    {
        return getLastUnits(count, blockIndex, useGenesis, [](const CachedBlockInfo &cb) { return cb.blockSize; });
    }

    std::vector<uint64_t> DatabaseBlockchainCache::getLastCumulativeDifficulties(
        size_t count,
        uint32_t blockIndex,
        UseGenesis useGenesis) const
    {
        return getLastUnits(
            count, blockIndex, useGenesis, [](const CachedBlockInfo &info) { return info.cumulativeDifficulty; });
    }

    std::vector<uint64_t> DatabaseBlockchainCache::getLastCumulativeDifficulties(size_t count) const
    {
        return getLastCumulativeDifficulties(count, getTopBlockIndex(), UseGenesis {true});
    }

    uint64_t DatabaseBlockchainCache::getDifficultyForNextBlock() const
    {
        return getDifficultyForNextBlock(getTopBlockIndex());
    }

    uint64_t DatabaseBlockchainCache::getDifficultyForNextBlock(uint32_t blockIndex) const
    {
        assert(blockIndex <= getTopBlockIndex());
        uint8_t nextBlockMajorVersion = getBlockMajorVersionForHeight(blockIndex + 1);
        auto timestamps = getLastTimestamps(
            currency.difficultyBlocksCountByBlockVersion(nextBlockMajorVersion, blockIndex),
            blockIndex,
            UseGenesis {false});
        auto commulativeDifficulties = getLastCumulativeDifficulties(
            currency.difficultyBlocksCountByBlockVersion(nextBlockMajorVersion, blockIndex),
            blockIndex,
            UseGenesis {false});
        return currency.getNextDifficulty(
            nextBlockMajorVersion, blockIndex, std::move(timestamps), std::move(commulativeDifficulties));
    }

    uint64_t DatabaseBlockchainCache::getCurrentCumulativeDifficulty() const
    {
        return getCachedBlockInfo(getTopBlockIndex()).cumulativeDifficulty;
    }

    uint64_t DatabaseBlockchainCache::getCurrentCumulativeDifficulty(uint32_t blockIndex) const
    {
        assert(blockIndex <= getTopBlockIndex());
        return getCachedBlockInfo(blockIndex).cumulativeDifficulty;
    }

    CachedBlockInfo DatabaseBlockchainCache::getTopBlockInfo() const
    {
        /* unitsCache holds the most recent blocks, ending at the top one, so
           its back entry is the info pushBlock would otherwise read back out
           of the database. Check it against the memoised top hash rather than
           trusting the invariant blindly - these values seed the next block's
           cumulative difficulty and emission totals, so a stale entry would
           corrupt the chain rather than merely slow things down. The compare
           is 32 bytes in memory; the read it replaces is a database round
           trip on every block applied. */
        if (!unitsCache.empty() && unitsCache.back().blockHash == getTopBlockHash())
        {
            return unitsCache.back();
        }

        return getCachedBlockInfo(getTopBlockIndex());
    }

    CachedBlockInfo DatabaseBlockchainCache::getCachedBlockInfo(uint32_t index) const
    {
        auto batch = BlockchainReadBatch().requestCachedBlock(index);
        auto result = readDatabase(batch);
        return result.getCachedBlocks().at(index);
    }

    uint64_t DatabaseBlockchainCache::getAlreadyGeneratedCoins() const
    {
        return getAlreadyGeneratedCoins(getTopBlockIndex());
    }

    uint64_t DatabaseBlockchainCache::getAlreadyGeneratedCoins(uint32_t blockIndex) const
    {
        return getCachedBlockInfo(blockIndex).alreadyGeneratedCoins;
    }

    uint64_t DatabaseBlockchainCache::getAlreadyGeneratedTransactions(uint32_t blockIndex) const
    {
        return getCachedBlockInfo(blockIndex).alreadyGeneratedTransactions;
    }

    std::vector<CachedBlockInfo>
        DatabaseBlockchainCache::getLastCachedUnits(uint32_t blockIndex, size_t count, UseGenesis useGenesis) const
    {
        assert(blockIndex <= getTopBlockIndex());

        std::vector<CachedBlockInfo> cachedResult;
        const uint32_t cacheStartIndex = (getTopBlockIndex() + 1) - static_cast<uint32_t>(unitsCache.size());

        count = std::min(unitsCache.size(), count);

        if (cacheStartIndex > blockIndex || count == 0)
        {
            return cachedResult;
        }

        count = std::min(blockIndex - cacheStartIndex + 1, static_cast<uint32_t>(count));
        uint32_t offset = static_cast<uint32_t>(blockIndex + 1 - count) - cacheStartIndex;

        assert(offset < unitsCache.size());

        if (!useGenesis && cacheStartIndex == 0 && offset == 0)
        {
            ++offset;
            --count;
        }

        if (offset >= unitsCache.size() || count == 0)
        {
            return cachedResult;
        }

        cachedResult.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            cachedResult.push_back(unitsCache[offset + i]);
        }

        return cachedResult;
    }

    std::vector<CachedBlockInfo>
        DatabaseBlockchainCache::getLastDbUnits(uint32_t blockIndex, size_t count, UseGenesis useGenesis) const
    {
        uint32_t readFrom = blockIndex + 1 - std::min(blockIndex + 1, static_cast<uint32_t>(count));
        if (readFrom == 0 && !useGenesis)
        {
            readFrom += 1;
        }

        uint32_t toRead = blockIndex - readFrom + 1;
        std::vector<CachedBlockInfo> units;
        units.reserve(toRead);

        const uint32_t step = 200;
        while (toRead > 0)
        {
            auto next = std::min(toRead, step);
            toRead -= next;

            BlockchainReadBatch batch;
            for (auto id = readFrom; id < readFrom + next; ++id)
            {
                batch.requestCachedBlock(id);
            }

            readFrom += next;

            auto res = readDatabase(batch);

            std::map<uint32_t, CachedBlockInfo> sortedResult(
                res.getCachedBlocks().begin(), res.getCachedBlocks().end());
            for (const auto &kv : sortedResult)
            {
                units.push_back(kv.second);
            }
            //    std::transform(sortedResult.begin(), sortedResult.end(), std::back_inserter(units),
            //                   [&](const std::pair<uint32_t, CachedBlockInfo>& cb) { return pred(cb.second); });
        }

        return units;
    }

    std::vector<uint64_t> DatabaseBlockchainCache::getLastUnits(
        size_t count,
        uint32_t blockIndex,
        UseGenesis useGenesis,
        std::function<uint64_t(const CachedBlockInfo &)> pred) const
    {
        assert(count <= std::numeric_limits<uint32_t>::max());

        auto cachedUnits = getLastCachedUnits(blockIndex, count, useGenesis);

        uint32_t availableUnits = blockIndex;
        if (useGenesis)
        {
            availableUnits += 1;
        }

        assert(availableUnits >= cachedUnits.size());

        if (availableUnits - cachedUnits.size() == 0)
        {
            std::vector<uint64_t> result;
            result.reserve(cachedUnits.size());
            for (const auto &unit : cachedUnits)
            {
                result.push_back(pred(unit));
            }

            return result;
        }

        assert(blockIndex + 1 >= cachedUnits.size());
        uint32_t dbIndex = blockIndex - static_cast<uint32_t>(cachedUnits.size());

        assert(count >= cachedUnits.size());
        size_t leftCount = count - cachedUnits.size();

        auto dbUnits = getLastDbUnits(dbIndex, leftCount, useGenesis);
        std::vector<uint64_t> result;
        result.reserve(dbUnits.size() + cachedUnits.size());
        for (const auto &unit : dbUnits)
        {
            result.push_back(pred(unit));
        }

        for (const auto &unit : cachedUnits)
        {
            result.push_back(pred(unit));
        }

        return result;
    }

    Crypto::Hash DatabaseBlockchainCache::getBlockHash(uint32_t blockIndex) const
    {
        if (blockIndex == getTopBlockIndex())
        {
            return getTopBlockHash();
        }

        auto batch = BlockchainReadBatch().requestCachedBlock(blockIndex);
        auto result = readDatabase(batch);
        return result.getCachedBlocks().at(blockIndex).blockHash;
    }

    std::vector<Crypto::Hash> DatabaseBlockchainCache::getBlockHashes(uint32_t startIndex, size_t maxCount) const
    {
        assert(startIndex <= getTopBlockIndex());
        assert(maxCount <= std::numeric_limits<uint32_t>::max());

        uint32_t count = std::min(getTopBlockIndex() - startIndex + 1, static_cast<uint32_t>(maxCount));
        if (count == 0)
        {
            return {};
        }

        BlockchainReadBatch request;
        auto index = startIndex;
        try {
            while (index != startIndex + count)
            {
                request.requestCachedBlock(index++);
            }
        } catch (std::exception &e)
        {
            logger(Logging::TRACE) << "DatabaseBlockchainCache::getBlockHashes:request.requestCachedBlock: " << e.what();
        }

        auto result = readDatabase(request);
        logger(Logging::TRACE) << "DatabaseBlockchainCache::getBlockHashes:result.getCachedBlocks().size(): " << std::to_string(result.getCachedBlocks().size());
        logger(Logging::TRACE) << "DatabaseBlockchainCache::getBlockHashes:count " << std::to_string(count);
        if (result.getCachedBlocks().size() > 0)
        {
            assert(result.getCachedBlocks().size() == count);

            std::vector<Crypto::Hash> hashes;
            hashes.reserve(count);

            std::map<uint32_t, CachedBlockInfo> sortedResult(
                result.getCachedBlocks().begin(), result.getCachedBlocks().end());

            std::transform(
                sortedResult.begin(),
                sortedResult.end(),
                std::back_inserter(hashes),
                [](const std::pair<uint32_t, CachedBlockInfo> &cb) { return cb.second.blockHash; });
            return hashes;
        } else
        {
            return {};
        }
    }

    IBlockchainCache *DatabaseBlockchainCache::getParent() const
    {
        return nullptr;
    }

    uint32_t DatabaseBlockchainCache::getStartBlockIndex() const
    {
        return 0;
    }

    size_t DatabaseBlockchainCache::getKeyOutputsCountForAmount(uint64_t amount, uint32_t blockIndex) const
    {
        uint32_t outputsCount = requestKeyOutputGlobalIndexesCountForAmount(amount, database);

        auto getOutput =
            std::bind(retrieveKeyOutputBlockIndex, std::placeholders::_1, std::placeholders::_2, std::ref(database));
        auto begin = DbOutputConstIterator(getOutput, amount, 0);
        auto end = DbOutputConstIterator(getOutput, amount, outputsCount);

        auto it = std::lower_bound(begin, end, blockIndex, [](uint32_t outputBlockIndex, uint32_t blockIndex) {
            return outputBlockIndex < blockIndex;
        });

        size_t result = static_cast<size_t>(std::distance(begin, it));
        logger(Logging::DEBUGGING) << "Key outputs count for amount " << amount << " is " << result
                                   << " by block index " << blockIndex;

        return result;
    }

    std::tuple<bool, uint64_t> DatabaseBlockchainCache::getBlockHeightForTimestamp(uint64_t timestamp) const
    {
        const auto midnight = roundToMidnight(timestamp);

        const auto [blockHeight, success] = requestClosestBlockIndexByTimestamp(midnight, database);

        /* Failed to read from DB */
        if (!success)
        {
            logger(Logging::DEBUGGING) << "getTimestampLowerBoundBlockIndex failed: failed to read database";
            throw std::runtime_error("Couldn't get closest to timestamp block index");
        }

        /* Failed to find the block height with this timestamp */
        if (!blockHeight)
        {
            return {false, 0};
        }

        return {true, *blockHeight};
    }

    uint32_t DatabaseBlockchainCache::getTimestampLowerBoundBlockIndex(uint64_t timestamp) const
    {
        auto midnight = roundToMidnight(timestamp);

        while (midnight > 0)
        {
            auto dbRes = requestClosestBlockIndexByTimestamp(midnight, database);
            if (!dbRes.second)
            {
                logger(Logging::DEBUGGING) << "getTimestampLowerBoundBlockIndex failed: failed to read database";
                throw std::runtime_error("Couldn't get closest to timestamp block index");
            }

            if (!dbRes.first)
            {
                midnight -= 60 * 60 * 24;
                continue;
            }

            return *dbRes.first;
        }

        return 0;
    }

    bool DatabaseBlockchainCache::getTransactionGlobalIndexes(
        const Crypto::Hash &transactionHash,
        std::vector<uint32_t> &globalIndexes) const
    {
        auto batch = BlockchainReadBatch().requestCachedTransaction(transactionHash);
        auto result = database.read(batch);
        if (result)
        {
            logger(Logging::DEBUGGING) << "getTransactionGlobalIndexes failed: failed to read database";
            return false;
        }

        auto readResult = batch.extractResult();
        auto it = readResult.getCachedTransactions().find(transactionHash);
        if (it == readResult.getCachedTransactions().end())
        {
            logger(Logging::DEBUGGING) << "getTransactionGlobalIndexes failed: cached transaction for hash "
                                       << transactionHash << " not present";
            return false;
        }

        globalIndexes = it->second.globalIndexes;
        return true;
    }

    size_t DatabaseBlockchainCache::getTransactionCount() const
    {
        return static_cast<size_t>(getCachedTransactionsCount());
    }

    uint32_t DatabaseBlockchainCache::getBlockIndexContainingTx(const Crypto::Hash &transactionHash) const
    {
        auto batch = BlockchainReadBatch().requestCachedTransaction(transactionHash);
        auto result = readDatabase(batch);
        return result.getCachedTransactions().at(transactionHash).blockIndex;
    }

    size_t DatabaseBlockchainCache::getChildCount() const
    {
        return children.size();
    }

    void DatabaseBlockchainCache::save() {}

    void DatabaseBlockchainCache::load() {}

    std::vector<BinaryArray> DatabaseBlockchainCache::getRawTransactions(
        const std::vector<Crypto::Hash> &transactions,
        std::vector<Crypto::Hash> &missedTransactions) const
    {
        std::vector<BinaryArray> found;
        getRawTransactions(transactions, found, missedTransactions);
        return found;
    }

    std::vector<BinaryArray>
        DatabaseBlockchainCache::getRawTransactions(const std::vector<Crypto::Hash> &transactions) const
    {
        std::vector<Crypto::Hash> missed;
        std::vector<BinaryArray> found;
        getRawTransactions(transactions, found, missed);
        return found;
    }

    void DatabaseBlockchainCache::getRawTransactions(
        const std::vector<Crypto::Hash> &transactions,
        std::vector<BinaryArray> &foundTransactions,
        std::vector<Crypto::Hash> &missedTransactions) const
    {
        BlockchainReadBatch batch;
        for (auto &hash : transactions)
        {
            batch.requestCachedTransaction(hash);
        }

        auto res = readDatabase(batch);
        for (auto &tx : res.getCachedTransactions())
        {
            batch.requestRawBlock(tx.second.blockIndex);
        }

        auto blocks = readDatabase(batch);

        foundTransactions.reserve(foundTransactions.size() + transactions.size());
        auto &hashesMap = res.getCachedTransactions();
        auto &blocksMap = blocks.getRawBlocks();
        for (const auto &hash : transactions)
        {
            auto transactionIt = hashesMap.find(hash);
            if (transactionIt == hashesMap.end())
            {
                logger(Logging::DEBUGGING)
                    << "detected missing transaction for hash " << hash << " in getRawTransaction";
                missedTransactions.push_back(hash);
                continue;
            }

            auto blockIt = blocksMap.find(transactionIt->second.blockIndex);
            if (blockIt == blocksMap.end())
            {
                logger(Logging::DEBUGGING)
                    << "detected missing transaction for hash " << hash << " in getRawTransaction";
                missedTransactions.push_back(hash);
                continue;
            }

            if (transactionIt->second.transactionIndex == 0)
            {
                auto block = fromBinaryArray<BlockTemplate>(blockIt->second.block);
                foundTransactions.emplace_back(toBinaryArray(block.baseTransaction));
            }
            else
            {
                assert(blockIt->second.transactions.size() >= transactionIt->second.transactionIndex - 1);
                foundTransactions.emplace_back(
                    blockIt->second.transactions[transactionIt->second.transactionIndex - 1]);
            }
        }
    }

    RawBlock DatabaseBlockchainCache::getBlockByIndex(uint32_t index) const
    {
        auto batch = BlockchainReadBatch().requestRawBlock(index);
        auto res = readDatabase(batch);
        return std::move(res.getRawBlocks().at(index));
    }

    bool DatabaseBlockchainCache::tryGetBlockByIndex(uint32_t index, RawBlock &block) const
    {
        auto batch = BlockchainReadBatch().requestRawBlock(index);
        auto res = readDatabase(batch);

        const auto &rawBlocks = res.getRawBlocks();
        const auto it = rawBlocks.find(index);

        if (it == rawBlocks.end())
        {
            /* Pruned away. The block info and hash indexes still name this
               height, so this is an expected answer on a pruned node, not a
               database fault - readDatabase has already thrown for those. */
            return false;
        }

        block = it->second;

        return true;
    }

    BinaryArray DatabaseBlockchainCache::getRawTransaction(uint32_t blockIndex, uint32_t transactionIndex) const
    {
        return getBlockByIndex(blockIndex).transactions.at(transactionIndex);
    }

    std::vector<Crypto::Hash> DatabaseBlockchainCache::getTransactionHashes() const
    {
        return {};
    }

    std::vector<uint32_t>
        DatabaseBlockchainCache::getRandomOutsByAmount(uint64_t amount, size_t count, uint32_t blockIndex) const
    {
        auto batch = BlockchainReadBatch().requestKeyOutputGlobalIndexesCountForAmount(amount);
        auto result = readDatabase(batch);
        auto outputsCount = result.getKeyOutputGlobalIndexesCountForAmounts();
        auto outputsToPick = std::min(static_cast<uint32_t>(count), outputsCount[amount]);

        std::vector<uint32_t> resultOuts;
        resultOuts.reserve(outputsToPick);

        ShuffleGenerator<uint32_t> generator(outputsCount[amount]);

        /* Candidates that turn out immature or locked cost a database read each
           and bring nothing back. Without a bound the only limit is the whole
           denomination's output count, so one request for a denomination whose
           outputs are almost all unusable reads every one of them. Past this
           many, return what was found - fewer than asked for is already a
           normal answer (see RpcServer::getRandomOuts). */
        const size_t maxUnusableCandidates = 256 + 100 * count;
        size_t unusableCandidates = 0;

        while (outputsToPick)
        {
            std::vector<uint32_t> globalIndexes;
            globalIndexes.reserve(outputsToPick);

            try
            {
                for (uint32_t i = 0; i < outputsToPick; ++i, globalIndexes.push_back(generator()))
                {
                }
                // std::generate_n(std::back_inserter(globalIndexes), outputsToPick, generator);
            }
            catch (const SequenceEnded &)
            {
                logger(Logging::TRACE) << "getRandomOutsByAmount: generator reached sequence end";
                return resultOuts;
            }

            /* Deciding whether a candidate decoy is mature needs two things: the
               output's unlock time and the height it was created at. Both are in
               KeyOutputInfo, so this is one read of one table. It used to be two:
               the unlock time here and the height from a parallel table keyed the
               same way, which is what folding that table into this one removed.
               Before that it was four, walking the transaction records. */
            std::vector<KeyOutputInfo> outputInfos;
            if (!requestKeyOutputInfos(
                    amount,
                    Common::ArrayView<uint32_t>(globalIndexes.data(), globalIndexes.size()),
                    database,
                    outputInfos))
            {
                logger(Logging::TRACE) << "getRandomOutsByAmount: requestKeyOutputInfos failed";
                throw std::runtime_error("Error while requesting key output info"); // TODO: make error code
            }

            assert(globalIndexes.size() == outputInfos.size());

            uint32_t uppperBlockIndex = 0;
            if (blockIndex > currency.minedMoneyUnlockWindow())
            {
                uppperBlockIndex = blockIndex - currency.minedMoneyUnlockWindow();
            }

            for (size_t i = 0; i < outputInfos.size(); ++i)
            {
                if (!isTransactionSpendTimeUnlocked(outputInfos[i].unlockTime, blockIndex)
                    || outputInfos[i].blockIndex > uppperBlockIndex)
                {
                    if (++unusableCandidates >= maxUnusableCandidates)
                    {
                        logger(Logging::TRACE) << "getRandomOutsByAmount: unusable candidate limit reached";
                        return resultOuts;
                    }

                    continue;
                }

                resultOuts.push_back(globalIndexes[i]);
                --outputsToPick;
            }
        }

        return resultOuts;
    }

    ExtractOutputKeysResult DatabaseBlockchainCache::extractKeyOutputs(
        uint64_t amount,
        uint32_t blockIndex,
        Common::ArrayView<uint32_t> globalIndexes,
        std::function<
            ExtractOutputKeysResult(const CachedTransactionInfo &info, PackedOutIndex index, uint32_t globalIndex)>
            callback) const
    {
        BlockchainReadBatch batch;
        for (auto it = globalIndexes.begin(); it != globalIndexes.end(); ++it)
        {
            batch.requestKeyOutputInfo(amount, *it);
        }

        auto result = readDatabase(batch).getKeyOutputInfo();
        std::map<std::pair<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex>, KeyOutputInfo> sortedResult(
            result.begin(), result.end());
        for (const auto &kv : sortedResult)
        {
            ExtendedTransactionInfo tx;
            tx.unlockTime = kv.second.unlockTime;
            tx.transactionHash = kv.second.transactionHash;
            tx.outputs.resize(kv.second.outputIndex + 1);
            tx.outputs[kv.second.outputIndex] = KeyOutput {kv.second.publicKey};
            PackedOutIndex fakePoi;
            fakePoi.outputIndex = kv.second.outputIndex;

            // TODO: change the interface of extractKeyOutputs to return vector of structures instead of passing
            // callback as predicate
            auto ret = callback(tx, fakePoi, kv.first.second);
            if (ret != ExtractOutputKeysResult::SUCCESS)
            {
                logger(Logging::DEBUGGING) << "extractKeyOutputs failed : callback returned error";
                return ret;
            }
        }

        return ExtractOutputKeysResult::SUCCESS;
    }

    std::vector<Crypto::Hash>
        DatabaseBlockchainCache::getTransactionHashesByPaymentId(const Crypto::Hash &paymentId) const
    {
        auto countBatch = BlockchainReadBatch().requestTransactionCountByPaymentId(paymentId);

        /* Keep the result alive - getTransactionCountByPaymentIds() hands back
           a reference into it, and BlockchainReadResult is move only. */
        const auto countResult = readDatabase(countBatch);
        const auto &counts = countResult.getTransactionCountByPaymentIds();
        const auto countIt = counts.find(paymentId);

        /* A payment ID that appears in no transaction has no entry at all.
           That is the ordinary answer to a lookup, not an error: this used to
           be .at(), which threw std::out_of_range for every payment ID that
           was not on chain. Nothing called this function, so nothing noticed. */
        if (countIt == counts.end())
        {
            return {};
        }

        const uint32_t transactionsCountByPaymentId = countIt->second;

        BlockchainReadBatch transactionBatch;
        for (uint32_t i = 0; i < transactionsCountByPaymentId; ++i)
        {
            transactionBatch.requestTransactionHashByPaymentId(paymentId, i);
        }

        auto result = readDatabase(transactionBatch);
        std::vector<Crypto::Hash> transactionHashes;
        transactionHashes.reserve(result.getTransactionHashesByPaymentIds().size());
        for (const auto &kv : result.getTransactionHashesByPaymentIds())
        {
            transactionHashes.emplace_back(kv.second);
        }

        return transactionHashes;
    }

    std::vector<Crypto::Hash>
        DatabaseBlockchainCache::getBlockHashesByTimestamps(uint64_t timestampBegin, size_t secondsCount) const
    {
        std::vector<Crypto::Hash> blockHashes;
        if (secondsCount == 0)
        {
            return blockHashes;
        }

        BlockchainReadBatch batch;
        for (uint64_t timestamp = timestampBegin; timestamp < timestampBegin + static_cast<uint64_t>(secondsCount);
             ++timestamp)
        {
            batch.requestBlockHashesByTimestamp(timestamp);
        }

        auto result = readDatabase(batch);
        for (uint64_t timestamp = timestampBegin; timestamp < timestampBegin + static_cast<uint64_t>(secondsCount);
             ++timestamp)
        {
            if (result.getBlockHashesByTimestamp().count(timestamp) == 0)
            {
                continue;
            }

            const auto &hashes = result.getBlockHashesByTimestamp().at(timestamp);
            blockHashes.insert(blockHashes.end(), hashes.begin(), hashes.end());
        }

        return blockHashes;
    }

    std::vector<RawBlock>
        DatabaseBlockchainCache::getNonEmptyBlocks(const uint64_t startHeight, const size_t blockCount) const
    {
        std::vector<RawBlock> orderedBlocks;

        const uint32_t storageBlockCount = getBlockCount();

        uint64_t height = startHeight;

        while (orderedBlocks.size() < blockCount && height < storageBlockCount)
        {
            uint64_t startHeight = height;

            /* Lets try taking the amount we need *2, to try and balance not needing
               multiple DB requests to get the amount we need of non empty blocks, with
               not taking too many */
            uint64_t endHeight = startHeight + (blockCount * 2);

            auto blockBatch = BlockchainReadBatch().requestRawBlocks(startHeight, endHeight);
            const auto rawBlocks = readDatabase(blockBatch).getRawBlocks();

            while (orderedBlocks.size() < blockCount && height < startHeight + rawBlocks.size())
            {
                const auto block = rawBlocks.at(height);

                height++;

                if (block.transactions.empty())
                {
                    continue;
                }

                orderedBlocks.push_back(block);
            }
        }

        return orderedBlocks;
    }

    std::vector<RawBlock>
        DatabaseBlockchainCache::getBlocksByHeight(const uint64_t startHeight, uint64_t endHeight) const
    {
        auto blockBatch = BlockchainReadBatch().requestRawBlocks(startHeight, endHeight);

        /* Get the info from the DB */
        auto rawBlocks = readDatabase(blockBatch).getRawBlocks();

        std::vector<RawBlock> orderedBlocks;
        orderedBlocks.reserve(rawBlocks.size());

        /* Order, and convert from map, to vector.

           Blocks a lite node never stored, and blocks pruning removed, are
           simply absent from the map - MultiGet drops keys it cannot find
           rather than reporting them. So the run has to stop at the first gap.
           Sizing the loop by rawBlocks.size() as this used to would walk past a
           gap and throw out of at(), or, when the gap was at the front, hand
           back a dense looking vector of blocks that begin somewhere other than
           startHeight - which every caller then numbers wrongly. */
        for (uint64_t height = startHeight; height < endHeight; height++)
        {
            const auto block = rawBlocks.find(static_cast<uint32_t>(height));

            if (block == rawBlocks.end())
            {
                break;
            }

            orderedBlocks.push_back(block->second);
        }

        return orderedBlocks;
    }

    bool DatabaseBlockchainCache::getWalletSyncBlock(
        uint32_t blockIndex,
        bool skipCoinbaseTransactions,
        WalletTypes::WalletBlockInfo &walletBlock) const
    {
        auto blockBatch = BlockchainReadBatch().requestCachedBlock(blockIndex).requestTransactionHashesByBlock(blockIndex);
        const auto blockResult = readDatabase(blockBatch);

        if (blockResult.getCachedBlocks().count(blockIndex) == 0
            || blockResult.getTransactionHashesByBlocks().count(blockIndex) == 0)
        {
            return false;
        }

        const auto &blockInfo = blockResult.getCachedBlocks().at(blockIndex);
        const auto &transactionHashes = blockResult.getTransactionHashesByBlocks().at(blockIndex);

        walletBlock.blockHeight = blockIndex;
        walletBlock.blockHash = blockInfo.blockHash;
        walletBlock.blockTimestamp = blockInfo.timestamp;
        walletBlock.transactions.clear();
        walletBlock.coinbaseTransaction.reset();

        if (transactionHashes.empty())
        {
            return true;
        }

        BlockchainReadBatch transactionBatch;
        for (const auto &hash : transactionHashes)
        {
            transactionBatch.requestCachedTransaction(hash);
        }

        const auto transactionsResult = readDatabase(transactionBatch);
        const auto &transactions = transactionsResult.getCachedTransactions();

        for (size_t i = 0; i < transactionHashes.size(); ++i)
        {
            const auto transactionIt = transactions.find(transactionHashes[i]);

            if (transactionIt == transactions.end())
            {
                continue;
            }

            if (i == 0)
            {
                if (!skipCoinbaseTransactions)
                {
                    walletBlock.coinbaseTransaction = toWalletRawCoinbaseTransaction(transactionIt->second);
                }

                continue;
            }

            walletBlock.transactions.push_back(toWalletRawTransaction(transactionIt->second));
        }

        return true;
    }

    std::unordered_map<Crypto::Hash, RawBlock>
        DatabaseBlockchainCache::getRawBlocksByHashes(const std::vector<Crypto::Hash> &blockHashes) const
    {
        std::unordered_map<Crypto::Hash, RawBlock> result;

        if (blockHashes.empty())
        {
            return result;
        }

        /* One round trip to turn every hash into a height. */
        BlockchainReadBatch indexBatch;
        for (const auto &hash : blockHashes)
        {
            indexBatch.requestBlockIndexByBlockHash(hash);
        }

        const auto indexes = readDatabase(indexBatch).getBlockIndexesByBlockHashes();

        if (indexes.empty())
        {
            return result;
        }

        /* One more to fetch every block those heights point at. */
        BlockchainReadBatch blockBatch;
        for (const auto &entry : indexes)
        {
            blockBatch.requestRawBlock(entry.second);
        }

        auto rawBlocks = readDatabase(blockBatch).getRawBlocks();

        for (const auto &entry : indexes)
        {
            const auto blockIt = rawBlocks.find(entry.second);

            if (blockIt == rawBlocks.end())
            {
                continue;
            }

            result.emplace(entry.first, blockIt->second);
        }

        return result;
    }

    std::vector<WalletTypes::WalletBlockInfo> DatabaseBlockchainCache::getWalletSyncBlocks(
        uint32_t startIndex,
        uint32_t endIndex,
        uint32_t scanEndIndex,
        bool skipCoinbaseTransactions,
        bool skipEmptyBlocks,
        uint64_t maxResponseBytes,
        uint32_t &scannedToIndex) const
    {
        std::vector<WalletTypes::WalletBlockInfo> walletBlocks;

        /* Nothing looked at yet. Callers read this as "no heights are
         * covered", which is the honest answer for an empty result. */
        scannedToIndex = 0;

        if (endIndex <= startIndex)
        {
            return walletBlocks;
        }

        /* A block with nothing but its coinbase holds nothing a wallet that
         * asked us to leave coinbases out could own, so there is nothing to
         * skip once it wants them. */
        skipEmptyBlocks = skipEmptyBlocks && skipCoinbaseTransactions;

        if (!skipEmptyBlocks || scanEndIndex < endIndex)
        {
            scanEndIndex = endIndex;
        }

        const uint32_t blockLimit = endIndex - startIndex;

        /* One round trip for the transaction hash list of every height we may
         * look at. These are small, and their length is what decides whether a
         * height is worth sending - reading them is what makes skipping safe,
         * where inferring emptiness from a cumulative counter would silently
         * drop a wallet's incoming transaction if the counter ever drifted. */
        BlockchainReadBatch hashBatch;
        for (uint32_t index = startIndex; index < scanEndIndex; ++index)
        {
            hashBatch.requestTransactionHashesByBlock(index);
        }

        const auto hashResult = readDatabase(hashBatch);
        const auto &hashesByBlock = hashResult.getTransactionHashesByBlocks();

        /* Transaction counts are known now the hash batch is in, so decide
         * which heights the response covers before reading any block headers
         * or transaction bodies. Reading the whole range first and trimming
         * afterwards would let a flood of large blocks balloon our memory
         * before we ever look at the budget. The first block is always
         * included so sync cannot stall. */
        const uint64_t transactionBudget =
            std::max<uint64_t>(1, maxResponseBytes / ESTIMATED_WALLET_SYNC_TRANSACTION_BYTES);

        std::vector<uint32_t> selected;
        selected.reserve(std::min<uint32_t>(blockLimit, 1024));

        uint64_t transactionsSoFar = 0;
        uint32_t lastScanned = 0;
        bool scannedAny = false;

        for (uint32_t index = startIndex; index < scanEndIndex; ++index)
        {
            const auto hashesIt = hashesByBlock.find(index);

            if (hashesIt == hashesByBlock.end())
            {
                /* Nothing stored at this height, so there is nothing beyond it
                 * either - the chain does not reach this far, or the read came
                 * back short. Stop rather than scanning a gap to its end. */
                break;
            }

            const uint64_t blockTransactions = hashesIt->second.size();

            if (!selected.empty() && transactionsSoFar + blockTransactions > transactionBudget)
            {
                break;
            }

            scannedAny = true;
            lastScanned = index;

            /* The hash list always leads with the coinbase, so a length of one
             * is a block with nothing else in it. */
            if (skipEmptyBlocks && blockTransactions <= 1)
            {
                continue;
            }

            transactionsSoFar += blockTransactions;
            selected.push_back(index);

            if (selected.size() >= blockLimit)
            {
                break;
            }
        }

        if (!scannedAny)
        {
            return walletBlocks;
        }

        /* Whatever else happened, say how far we looked. Without this a window
         * of nothing but empty blocks comes back empty, which a wallet reads as
         * "fully synced" - it would stop here and never ask for the rest of the
         * chain. */
        if (selected.empty() || selected.back() != lastScanned)
        {
            selected.push_back(lastScanned);
        }

        /* One round trip for the headers of the heights we settled on. */
        BlockchainReadBatch blockBatch;
        for (const uint32_t index : selected)
        {
            blockBatch.requestCachedBlock(index);
        }

        const auto blockResult = readDatabase(blockBatch);
        const auto &cachedBlocks = blockResult.getCachedBlocks();

        /* Then one for their transactions. The coinbase leads every hash list
         * and is thrown away again below when the wallet has opted out of it,
         * so there is no reason to read it back. */
        BlockchainReadBatch transactionBatch;
        bool haveTransactions = false;

        for (const uint32_t index : selected)
        {
            const auto hashesIt = hashesByBlock.find(index);

            if (hashesIt == hashesByBlock.end())
            {
                continue;
            }

            const auto &transactionHashes = hashesIt->second;

            for (size_t i = skipCoinbaseTransactions ? 1 : 0; i < transactionHashes.size(); ++i)
            {
                transactionBatch.requestCachedTransaction(transactionHashes[i]);
                haveTransactions = true;
            }
        }

        const auto transactions = haveTransactions
            ? readDatabase(transactionBatch).getCachedTransactions()
            : std::unordered_map<Crypto::Hash, ExtendedTransactionInfo>();

        walletBlocks.reserve(selected.size());

        uint64_t responseBytes = 0;

        for (const uint32_t index : selected)
        {
            const auto blockIt = cachedBlocks.find(index);
            const auto hashesIt = hashesByBlock.find(index);

            /* The hash list said this height was worth sending but its header
             * has gone - a torn read against a reorganisation, most likely.
             * Stop rather than skipping past it: we would be claiming to have
             * covered a block whose transactions we never sent, and the caller
             * would never come back for them. */
            if (blockIt == cachedBlocks.end() || hashesIt == hashesByBlock.end())
            {
                break;
            }

            const auto &transactionHashes = hashesIt->second;

            WalletTypes::WalletBlockInfo walletBlock;
            walletBlock.blockHeight = index;
            walletBlock.blockHash = blockIt->second.blockHash;
            walletBlock.blockTimestamp = blockIt->second.timestamp;

            for (size_t i = skipCoinbaseTransactions ? 1 : 0; i < transactionHashes.size(); ++i)
            {
                const auto transactionIt = transactions.find(transactionHashes[i]);

                if (transactionIt == transactions.end())
                {
                    continue;
                }

                if (i == 0)
                {
                    walletBlock.coinbaseTransaction = toWalletRawCoinbaseTransaction(transactionIt->second);

                    continue;
                }

                walletBlock.transactions.push_back(toWalletRawTransaction(transactionIt->second));
            }

            responseBytes += walletBlock.memoryUsage();

            walletBlocks.push_back(std::move(walletBlock));

            /* Everything up to here is either in this response or was read and
             * found to hold nothing worth sending. Claiming coverage only as
             * blocks actually go out means a response cut short - by the byte
             * budget below, or by the missing header above - never invites the
             * caller to skip past heights it has not seen. */
            scannedToIndex = index;

            /* Budget is checked after appending so the first block always goes
             * out, however large it is. */
            if (responseBytes >= maxResponseBytes)
            {
                break;
            }
        }

        return walletBlocks;
    }

    std::vector<Crypto::Hash>
        DatabaseBlockchainCache::getTransactionHashesByBlockRange(uint64_t startHeight, uint64_t endHeight) const
    {
        std::vector<Crypto::Hash> hashes;

        if (startHeight >= endHeight)
        {
            return hashes;
        }

        BlockchainReadBatch batch;
        for (uint64_t height = startHeight; height < endHeight; ++height)
        {
            batch.requestTransactionHashesByBlock(static_cast<uint32_t>(height));
        }

        const auto result = readDatabase(batch);
        const auto &byBlocks = result.getTransactionHashesByBlocks();

        for (uint64_t height = startHeight; height < endHeight; ++height)
        {
            const auto it = byBlocks.find(static_cast<uint32_t>(height));
            if (it == byBlocks.end())
            {
                continue;
            }

            hashes.insert(hashes.end(), it->second.begin(), it->second.end());
        }

        return hashes;
    }

    size_t DatabaseBlockchainCache::pruneStoredRawBlocks(uint32_t pruneDepth)
    {
        if (pruneDepth == 0)
        {
            return 0;
        }

        const uint64_t topHeight = static_cast<uint64_t>(getTopBlockIndex()) + 1;

        if (topHeight <= pruneDepth)
        {
            return 0;
        }

        const uint64_t pruneBeforeHeight = topHeight - pruneDepth;
        const uint32_t pruneBatchSize = 10000;

        size_t removed = 0;

        for (uint64_t start = 0; start < pruneBeforeHeight; start += pruneBatchSize)
        {
            const uint64_t end = std::min<uint64_t>(pruneBeforeHeight, start + pruneBatchSize);
            BlockchainWriteBatch writeBatch;

            for (uint64_t index = start; index < end; ++index)
            {
                writeBatch.removeRawBlock(static_cast<uint32_t>(index));
            }

            const auto error = database.write(writeBatch);

            if (error)
            {
                throw std::runtime_error("Failed to prune raw blocks: " + error.message());
            }

            removed += static_cast<size_t>(end - start);
        }

        return removed;
    }

    namespace
    {
        /* Keys are not stored as raw strings. DB::serializeKey wraps the
           (prefix, key) pair in the KV binary format, so a stored key never
           literally begins with its table prefix - it begins with the format
           header. What every key of one table does share is the serialized
           preamble: the 9 byte header, the field count, the field name length
           and the field name, which is the prefix itself. RocksDB sorts
           bytewise, so keys of one table are contiguous under that preamble and
           a prefix scan works once you scan for the right bytes.

           Derived from the serializer rather than hardcoded, and the layout is
           checked rather than assumed: getting this wrong reports every table as
           empty, which reads exactly like a database that legitimately has
           nothing in it. */
        std::string tableKeyPrefix(const std::string &tablePrefix)
        {
            /* The key's own type does not matter here - the preamble ends before
               the value begins - so any probe key gives the same bytes. */
            const std::string probe = DB::serializeKey(tablePrefix, uint32_t {0});

            const size_t nameOffset = sizeof(KVBinaryStorageBlockHeader) + 1 /* field count */ + 1 /* name length */;
            const size_t end = nameOffset + tablePrefix.size();

            if (probe.size() < end || probe.compare(nameOffset, tablePrefix.size(), tablePrefix) != 0)
            {
                throw std::runtime_error(
                    "Database key layout is not what measureStorage expects; the prefix scan would silently report "
                    "every table as empty");
            }

            return probe.substr(0, end);
        }
    } // namespace

    std::map<std::string, StorageStats> DatabaseBlockchainCache::measureStorage() const
    {
        /* Named for what they hold rather than by prefix letter, so the report
           reads as something you can act on. Kept in the order a snapshot would
           carry them: the three that a snapshot must serialise first, then the
           tables a lite node drops or an importer rebuilds. */
        const std::vector<std::pair<std::string, std::string>> tables = {
            {"key output info (snapshot)", DB::KEY_OUTPUT_KEY_PREFIX},
            {"key output indexes (snapshot)", DB::KEY_OUTPUT_AMOUNT_PREFIX},
            {"spent key images (snapshot)", DB::KEY_IMAGE_TO_BLOCK_INDEX_PREFIX},
            {"block info (snapshot)", DB::BLOCK_INDEX_TO_BLOCK_INFO_PREFIX},
            {"block hash to index (derived)", DB::BLOCK_HASH_TO_BLOCK_INDEX_PREFIX},
            {"key output amounts (derived)", DB::KEY_OUTPUT_AMOUNTS_COUNT_PREFIX},
            {"raw blocks (lite drops)", DB::BLOCK_INDEX_TO_RAW_BLOCK_PREFIX},
            {"transaction info (lite drops)", DB::TRANSACTION_HASH_TO_TRANSACTION_INFO_PREFIX},
            {"block tx hashes (lite drops)", DB::BLOCK_INDEX_TO_TX_HASHES_PREFIX},
            {"block key images (no longer written)", DB::BLOCK_INDEX_TO_KEY_IMAGE_PREFIX},
            {"payment ids (lite drops)", DB::PAYMENT_ID_TO_TX_HASH_PREFIX},
            {"timestamp to hashes (lite drops)", DB::TIMESTAMP_TO_BLOCKHASHES_PREFIX},
            {"closest timestamp (lite drops)", DB::CLOSEST_TIMESTAMP_BLOCK_INDEX_PREFIX},
        };

        std::map<std::string, StorageStats> result;

        /* The scans run in the order above and the biggest table comes first, so
           without a line per table this is many silent minutes on a synced chain
           - and four times that on a full node. Report each one as it lands. */
        size_t tableNumber = 0;

        for (const auto &[name, prefix] : tables)
        {
            StorageStats stats;

            const auto started = std::chrono::steady_clock::now();

            logger(Logging::INFO) << "measureStorage: walking " << name << " (" << ++tableNumber << "/"
                                  << tables.size() << ")...";

            const auto error =
                database.iterate(tableKeyPrefix(prefix), [&stats](const std::string &key, const std::string &value) {
                stats.records++;
                stats.keyBytes += key.size();
                stats.valueBytes += value.size();
                return true;
            });

            if (error)
            {
                logger(Logging::ERROR) << "measureStorage: failed walking " << name << ": " << error.message();
                throw std::system_error(error);
            }

            const auto seconds =
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();

            logger(Logging::INFO) << "measureStorage: " << name << ": " << stats.records << " records, "
                                  << (stats.totalBytes() / (1024 * 1024)) << " MB logical, " << seconds << "s";

            result.emplace(name, stats);
        }

        return result;
    }

    SnapshotWalkStats DatabaseBlockchainCache::walkSnapshotRecords(
        const uint32_t snapshotHeight,
        const std::function<void(const std::string &key, const std::string &value)> &sink,
        const std::function<bool(const std::string &table, uint64_t scanned, uint64_t kept)> &progress) const
    {
        if (snapshotHeight == 0)
        {
            throw std::runtime_error("A lite snapshot describes the chain below a height, so that height cannot be 0");
        }

        SnapshotWalkStats stats;

        /* iterate() has no way to report why a callback stopped, so the reason
           is carried out by hand: a throw from inside the callback would cross
           the RocksDB iterator, and cancellation is not an error to log. */
        std::string failure;

        bool cancelled = false;

        uint64_t scanned = 0;

        /* Tables are walked in ascending prefix order - "6" then "7" then "j" -
           which is also the order their keys sort in, because every key of these
           tables shares an identical preamble ending in the one byte prefix. The
           payload is therefore globally sorted and the importer can build SST
           files straight from it. Writer::add re-checks rather than trusting
           this reasoning. */
        const auto walk =
            [&](const std::string &tablePrefix,
                const std::string &name,
                uint64_t &keptCounter,
                const std::function<bool(const std::string &, const std::string &, std::string &)> &keep) {
                scanned = 0;
                keptCounter = 0;

                const auto error = database.iterate(
                    tableKeyPrefix(tablePrefix), [&](const std::string &key, const std::string &value) {
                        scanned++;

                        try
                        {
                            std::string normalised;

                            if (keep(key, value, normalised))
                            {
                                sink(key, normalised);
                                keptCounter++;
                            }
                        }
                        catch (const std::exception &e)
                        {
                            failure = "while walking " + name + ": " + e.what();

                            return false;
                        }

                        /* Checked often enough that a console command can be
                           cancelled, rarely enough that the check is free. */
                        if ((scanned & 0xffff) == 0 && !progress(name, scanned, keptCounter))
                        {
                            cancelled = true;

                            return false;
                        }

                        return true;
                    });

                if (error)
                {
                    throw std::runtime_error("Failed reading " + name + ": " + error.message());
                }

                if (!failure.empty())
                {
                    throw std::runtime_error(failure);
                }

                if (cancelled)
                {
                    throw std::runtime_error("Lite snapshot export cancelled");
                }

                progress(name, scanned, keptCounter);
            };

        /* Block info. The key carries the height, so this is also where the
           transaction counter as of the snapshot top block comes from -
           CachedBlockInfo maintains it for skipped transactions precisely so it
           stays a chain wide total on a lite node. */
        bool sawTopBlock = false;

        walk(
            DB::BLOCK_INDEX_TO_BLOCK_INFO_PREFIX,
            "block info",
            stats.blockInfoRecords,
            [&](const std::string &key, const std::string &value, std::string &out) {
                std::pair<std::string, uint32_t> decodedKey;
                DB::deserialize(key, decodedKey, DB::BLOCK_INDEX_TO_BLOCK_INFO_PREFIX);

                if (decodedKey.second >= snapshotHeight)
                {
                    return false;
                }

                if (decodedKey.second == snapshotHeight - 1)
                {
                    CachedBlockInfo info;
                    DB::deserialize(value, info, DB::BLOCK_INDEX_TO_BLOCK_INFO_PREFIX);

                    stats.transactionsCount = info.alreadyGeneratedTransactions;
                    sawTopBlock = true;
                }

                out = value;

                return true;
            });

        if (stats.blockInfoRecords != snapshotHeight || !sawTopBlock)
        {
            throw std::runtime_error(
                "This node holds " + std::to_string(stats.blockInfoRecords) + " blocks below height "
                + std::to_string(snapshotHeight) + ", and a snapshot needs all " + std::to_string(snapshotHeight)
                + " of them. Let it finish syncing first.");
        }

        /* Spent key images. The value is the block the image was spent in, which
           is what decides whether it belongs in this snapshot. */
        walk(
            DB::KEY_IMAGE_TO_BLOCK_INDEX_PREFIX,
            "spent key images",
            stats.keyImageRecords,
            [&](const std::string &, const std::string &value, std::string &out) {
                uint32_t spentAt = 0;
                DB::deserialize(value, spentAt, DB::KEY_IMAGE_TO_BLOCK_INDEX_PREFIX);

                if (spentAt >= snapshotHeight)
                {
                    return false;
                }

                out = value;

                return true;
            });

        /* Key output info, the bulk of the file.

           Two things happen per record. The value is normalised to the form a
           lite node writes - transactionHash zeroed, because below the lite
           height its only consumer is an explorer answer a lite node cannot
           give - so that a full node and a lite node exporting at the same
           height produce the same digest. And the amount is read out of the key
           to count distinct amounts, which the importer derives independently
           and checks against the header. */
        std::optional<IBlockchainCache::Amount> lastAmount;

        walk(
            DB::KEY_OUTPUT_KEY_PREFIX,
            "key output info",
            stats.keyOutputRecords,
            [&](const std::string &key, const std::string &value, std::string &out) {
                KeyOutputInfo info;
                DB::deserialize(value, info, DB::KEY_OUTPUT_KEY_PREFIX);

                if (info.blockIndex >= snapshotHeight)
                {
                    return false;
                }

                std::pair<std::string, std::pair<IBlockchainCache::Amount, IBlockchainCache::GlobalOutputIndex>>
                    decodedKey;
                DB::deserialize(key, decodedKey, DB::KEY_OUTPUT_KEY_PREFIX);

                const auto amount = decodedKey.second.first;

                /* Keys sort by amount before global index, so every record of
                   one amount is contiguous and a change of amount is a new one.
                   No set, on a table this size. */
                if (!lastAmount || *lastAmount != amount)
                {
                    stats.keyOutputAmountsCount++;
                    lastAmount = amount;
                }

                info.transactionHash = Crypto::Hash {};

                out = DB::serialize(info, DB::KEY_OUTPUT_KEY_PREFIX);

                return true;
            });

        return stats;
    }

    std::error_code DatabaseBlockchainCache::compactDatabase()
    {
        return database.compact();
    }

    std::pair<std::error_code, std::string> DatabaseBlockchainCache::compactDatabaseDetailed(bool rewriteBottommost)
    {
        return database.compactDetailed(rewriteBottommost);
    }

    void DatabaseBlockchainCache::cancelDatabaseCompaction(bool cancel)
    {
        database.cancelCompaction(cancel);
    }

    std::unordered_map<Crypto::Hash, std::vector<uint64_t>>
        DatabaseBlockchainCache::getGlobalIndexes(const std::vector<Crypto::Hash> transactionHashes) const
    {
        if (transactionHashes.empty())
        {
            return {};
        }

        auto txBatch = BlockchainReadBatch().requestCachedTransactions(transactionHashes);

        database.read(txBatch);

        auto txs = txBatch.extractResult().getCachedTransactions();

        std::unordered_map<Crypto::Hash, std::vector<uint64_t>> indexes;

        for (const auto &[txHash, transaction] : txs)
        {
            indexes[txHash].assign(transaction.globalIndexes.begin(), transaction.globalIndexes.end());
        }

        return indexes;
    }

    DatabaseBlockchainCache::ExtendedPushedBlockInfo
        DatabaseBlockchainCache::getExtendedPushedBlockInfo(uint32_t blockIndex) const
    {
        assert(blockIndex <= getTopBlockIndex());

        auto batch = BlockchainReadBatch().requestRawBlock(blockIndex).requestCachedBlock(blockIndex);

        if (blockIndex > 0)
        {
            batch.requestCachedBlock(blockIndex - 1);
        }

        auto dbResult = readDatabase(batch);
        const CachedBlockInfo &blockInfo = dbResult.getCachedBlocks().at(blockIndex);
        const CachedBlockInfo &previousBlockInfo =
            blockIndex > 0 ? dbResult.getCachedBlocks().at(blockIndex - 1) : NULL_CACHED_BLOCK_INFO;

        ExtendedPushedBlockInfo extendedInfo;

        extendedInfo.pushedBlockInfo.rawBlock = dbResult.getRawBlocks().at(blockIndex);
        extendedInfo.pushedBlockInfo.blockSize = blockInfo.blockSize;
        {
            uint64_t diffDelta =
                blockInfo.cumulativeDifficulty - previousBlockInfo.cumulativeDifficulty;
            if (diffDelta == 0)
            {
                // The DB stores cumulative difficulty as uint64_t.  A block that was
                // originally accepted under an older version of the code (before the
                // difficulty-overflow guard in Currency::nextDifficulty was paired with
                // an addBlock zero-check) may have been recorded with difficulty 0,
                // leaving consecutive blocks with identical cumulative difficulties.
                // Substitute 1 so that the temporary BlockchainCache created by
                // split() / rewind() does not assert-fail.  The substitute value only
                // affects the transient in-memory cache used to enumerate the blocks
                // being removed; it is never written back to the database.
                logger(Logging::WARNING) << "Block at index " << blockIndex
                                         << " has zero block difficulty in DB "
                                            "(cumulativeDifficulty unchanged from previous block); "
                                            "substituting 1 to allow split/rewind to proceed";
                diffDelta = 1;
            }
            extendedInfo.pushedBlockInfo.blockDifficulty = diffDelta;
        }
        extendedInfo.pushedBlockInfo.generatedCoins =
            blockInfo.alreadyGeneratedCoins - previousBlockInfo.alreadyGeneratedCoins;

        /* The key images this block spent, which undoing it has to release. They
           used to come from a block index -> key images list stored for nothing
           else, a second copy of every key image on the chain. The block's own
           transactions say the same thing, and the raw block is in hand. */
        std::vector<CachedTransaction> transactions;

        if (!Utils::restoreCachedTransactions(extendedInfo.pushedBlockInfo.rawBlock.transactions, transactions))
        {
            throw std::runtime_error("Failed to parse the transactions of block " + std::to_string(blockIndex));
        }

        for (const auto &transaction : transactions)
        {
            for (const auto &input : transaction.getTransaction().inputs)
            {
                if (std::holds_alternative<KeyInput>(input))
                {
                    extendedInfo.pushedBlockInfo.validatorState.spentKeyImages.insert(
                        std::get<KeyInput>(input).keyImage);
                }
            }
        }

        extendedInfo.timestamp = blockInfo.timestamp;

        return extendedInfo;
    }

    void DatabaseBlockchainCache::setParent(IBlockchainCache * /*ptr*/)
    {
        // setParent is not applicable to the root database-backed cache segment.
    }

    void DatabaseBlockchainCache::addChild(IBlockchainCache *ptr)
    {
        if (std::find(children.begin(), children.end(), ptr) == children.end())
        {
            children.push_back(ptr);
        }
    }

    bool DatabaseBlockchainCache::deleteChild(IBlockchainCache *ptr)
    {
        auto it = std::remove(children.begin(), children.end(), ptr);
        auto res = it != children.end();
        children.erase(it, children.end());
        return res;
    }

    BlockchainReadResult DatabaseBlockchainCache::readDatabase(BlockchainReadBatch &batch) const
    {
        /* A bulk load keeps whole runs of blocks in memory before writing them,
           and this read cannot see them. Flushing first is what makes every
           reader in this class correct during an import without any of them
           having to know an import is happening. The memos on the two hot
           lookups are what keep this from firing once a block. */
        flushBulkBatch();

        auto result = database.read(batch);
        if (result)
        {
            logger(Logging::ERROR) << "failed to read database, error is " << result.message();
            throw std::runtime_error(result.message());
        }

        return batch.extractResult();
    }

    void DatabaseBlockchainCache::beginBulkLoad(uint32_t blocksPerWrite)
    {
        if (blocksPerWrite == 0)
        {
            blocksPerWrite = 1;
        }

        /* Anything already pending belongs to whatever was running before, and
           there should be nothing - but flushing costs nothing either. */
        flushBulkBatch();

        clearBulkLoadMemos();

        /* Nothing above genesis means both memoised tables are empty on disk -
           see bulkMemosAuthoritative - so from here on this class knows their
           entire contents and never has to ask. */
        bulkMemosAuthoritative = getTopBlockIndex() == 0;

        bulkBatchBlockLimit = blocksPerWrite;

        logger(Logging::DEBUGGING) << "bulk load opened, " << blocksPerWrite << " blocks per database write, memos "
                                   << (bulkMemosAuthoritative ? "authoritative" : "advisory");
    }

    void DatabaseBlockchainCache::endBulkLoad()
    {
        flushBulkBatch();

        bulkBatchBlockLimit = 0;

        clearBulkLoadMemos();
    }

    void DatabaseBlockchainCache::clearBulkLoadMemos()
    {
        bulkMemosAuthoritative = false;

        bulkTimestamps.clear();
        bulkTimestampOrder.clear();
        bulkTimestampsHighestEvicted = 0;
        bulkTimestampsHaveEvicted = false;

        bulkPaymentIdCounts.clear();
        bulkPaymentIdOrder.clear();
        bulkPaymentIdsHaveEvicted = false;
    }

    void DatabaseBlockchainCache::flushBulkBatch() const
    {
        if (bulkBatchBlocks == 0)
        {
            return;
        }

        /* Taken before the write, so a throw cannot leave the counters claiming
           blocks that are no longer in the batch. */
        const uint32_t blocks = bulkBatchBlocks;
        const bool sync = bulkBatchNeedsSync;

        bulkBatchBlocks = 0;
        bulkBatchNeedsSync = false;

        const auto res = database.write(bulkBatch, sync);

        /* extractRawDataToInsert moves the vectors out, which leaves them valid
           but unspecified, so the batch is replaced rather than reused. */
        bulkBatch = BlockchainWriteBatch();

        if (res)
        {
            logger(Logging::ERROR) << "bulk load write of " << blocks << " blocks failed: " << res.message();
            throw std::runtime_error(res.message());
        }
    }

    void DatabaseBlockchainCache::rememberBulkTimestamp(uint64_t timestamp, const std::vector<Crypto::Hash> &blockHashes)
    {
        /* Roughly a day of chain time at any sane block target, which is orders
           of magnitude more slack than a block timestamp is allowed to have
           against its neighbours. */
        const size_t BULK_TIMESTAMP_MEMO_ENTRIES = 100000;

        if (bulkTimestamps.emplace(timestamp, blockHashes).second)
        {
            bulkTimestampOrder.push_back(timestamp);
        }
        else
        {
            bulkTimestamps[timestamp] = blockHashes;
        }

        while (bulkTimestampOrder.size() > BULK_TIMESTAMP_MEMO_ENTRIES)
        {
            const uint64_t evicted = bulkTimestampOrder.front();
            bulkTimestampOrder.pop_front();
            bulkTimestamps.erase(evicted);

            bulkTimestampsHighestEvicted = std::max(bulkTimestampsHighestEvicted, evicted);
            bulkTimestampsHaveEvicted = true;
        }
    }

    void DatabaseBlockchainCache::rememberBulkPaymentIdCount(const Crypto::Hash &paymentId, uint32_t count)
    {
        /* Sized to hold every distinct payment id a real chain has rather than
           to be small: the moment one is evicted, misses stop being conclusive
           and each one costs a database read and a batch flush. Two million
           entries of a 32 byte key and a 4 byte count is on the order of a
           hundred megabytes, and only if the chain actually has that many - the
           map grows as it is filled. */
        const size_t BULK_PAYMENT_ID_MEMO_ENTRIES = 2097152;

        if (bulkPaymentIdCounts.emplace(paymentId, count).second)
        {
            bulkPaymentIdOrder.push_back(paymentId);
        }
        else
        {
            bulkPaymentIdCounts[paymentId] = count;
        }

        while (bulkPaymentIdOrder.size() > BULK_PAYMENT_ID_MEMO_ENTRIES)
        {
            const Crypto::Hash evicted = bulkPaymentIdOrder.front();
            bulkPaymentIdOrder.pop_front();
            bulkPaymentIdCounts.erase(evicted);

            if (!bulkPaymentIdsHaveEvicted)
            {
                logger(Logging::INFO) << "Bulk load has seen more than " << BULK_PAYMENT_ID_MEMO_ENTRIES
                                      << " distinct payment ids; falling back to reading their counts from the "
                                         "database, which will slow the import down.";
            }

            bulkPaymentIdsHaveEvicted = true;
        }
    }

    void DatabaseBlockchainCache::addGenesisBlock(CachedBlock &&genesisBlock)
    {
        uint64_t minerReward = 0;
        for (const TransactionOutput &output : genesisBlock.getBlock().baseTransaction.outputs)
        {
            minerReward += output.amount;
        }

        assert(minerReward > 0);

        uint64_t baseTransactionSize = getObjectBinarySize(genesisBlock.getBlock().baseTransaction);
        assert(baseTransactionSize < std::numeric_limits<uint32_t>::max());

        BlockchainWriteBatch batch;

        CachedBlockInfo blockInfo {genesisBlock.getBlockHash(),
                                   genesisBlock.getBlock().timestamp,
                                   1,
                                   minerReward,
                                   1,
                                   uint32_t(baseTransactionSize)};

        auto baseTransaction = genesisBlock.getBlock().baseTransaction;
        auto cachedBaseTransaction = CachedTransaction {std::move(baseTransaction)};

        pushTransaction(cachedBaseTransaction, 0, 0, batch);

        batch.insertCachedBlock(blockInfo, 0, {cachedBaseTransaction.getTransactionHash()});
        batch.insertRawBlock(0, {toBinaryArray(genesisBlock.getBlock()), {}});
        batch.insertClosestTimestampBlockIndex(roundToMidnight(genesisBlock.getBlock().timestamp), 0);

        auto res = database.write(batch);
        if (res)
        {
            logger(Logging::ERROR) << "addGenesisBlock failed: failed to write to database, " << res.message();
            throw std::runtime_error(res.message());
        }

        topBlockHash = genesisBlock.getBlockHash();

        unitsCache.push_back(blockInfo);
    }

} // namespace CryptoNote

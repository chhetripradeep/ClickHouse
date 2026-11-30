#pragma once

#include <SimCommon.h>

#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/WriteBufferFromFileBase.h>

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>

namespace rmt_sim
{

/// Deterministic fault-injecting `IObjectStorage` wrapper over `DB::LocalObjectStorage`
/// with an always-on **Zero-Copy Blob Safety Oracle**:
/// - Tracks every blob key ever created and deleted across all replicas sharing the bucket.
/// - Immediately trips a `ZERO_COPY_USE_AFTER_DELETE` violation if any replica reads a deleted blob.
/// - Can inject deterministic transient S3 I/O faults.
class SimZeroCopyObjectStorage final : public DB::IObjectStorage
{
public:
    struct OracleState
    {
        std::mutex mu;
        std::set<std::string> live_blobs;
        std::set<std::string> deleted_blobs;
        uint64_t total_writes = 0;
        uint64_t total_reads = 0;
        uint64_t total_deletes = 0;
        uint64_t use_after_delete_violations = 0;
        std::string first_violation;

        double transient_error_prob = 0.0;
        SimRandom rng{1};
    };

    SimZeroCopyObjectStorage(
        const std::string & disk_name_,
        const std::string & key_prefix_,
        std::shared_ptr<OracleState> oracle_,
        CoverageTracker & coverage_)
        : inner(std::make_shared<DB::LocalObjectStorage>(
              DB::LocalObjectStorageSettings(disk_name_, key_prefix_, /*read_only_=*/false)))
        , oracle(std::move(oracle_))
        , coverage(coverage_)
    {
    }

    std::string getName() const override { return "SimZeroCopyS3"; }
    std::string getDiskName() const override { return inner->getDiskName(); }
    DB::ObjectStorageType getType() const override { return DB::ObjectStorageType::Local; }
    std::string getCommonKeyPrefix() const override { return inner->getCommonKeyPrefix(); }
    std::string getDescription() const override { return inner->getDescription(); }
    bool isReadOnly() const override { return false; }

    /// Report remote=true so `DiskObjectStorage` and `StorageReplicatedMergeTree` activate
    /// full Zero-Copy replication (`allow_remote_fs_zero_copy_replication`)!
    bool isRemote() const override { return true; }
    bool supportsAtomicWrite() const override { return true; }
    std::string getObjectsNamespace() const override { return "sim_s3"; }
    DB::ObjectStorageKeyGeneratorPtr createKeyGenerator() const override { return inner->createKeyGenerator(); }

    bool exists(const DB::StoredObject & object) const override
    {
        return inner->exists(object);
    }

    std::unique_ptr<DB::ReadBufferFromFileBase> readObject(
        const DB::StoredObject & object,
        const DB::ReadSettings & read_settings,
        std::optional<size_t> read_hint = {},
        bool use_external_buffer = false,
        bool restrict_seek = false) const override
    {
        checkReadSafety(object.remote_path);
        return inner->readObject(object, read_settings, read_hint, use_external_buffer, restrict_seek);
    }

    DB::SmallObjectDataWithMetadata readSmallObjectAndGetObjectMetadata(
        const DB::StoredObject & object,
        const DB::ReadSettings & read_settings,
        size_t max_size_bytes,
        std::optional<size_t> read_hint = {}) const override
    {
        checkReadSafety(object.remote_path);
        return inner->readSmallObjectAndGetObjectMetadata(object, read_settings, max_size_bytes, read_hint);
    }

    std::unique_ptr<DB::WriteBufferFromFileBase> writeObject(
        const DB::StoredObject & object,
        DB::WriteMode mode,
        std::optional<DB::ObjectAttributes> attributes = {},
        size_t buf_size = DB::DBMS_DEFAULT_BUFFER_SIZE,
        const DB::WriteSettings & write_settings = {}) override
    {
        {
            std::lock_guard lock(oracle->mu);
            ++oracle->total_writes;
            oracle->live_blobs.insert(object.remote_path);
            oracle->deleted_blobs.erase(object.remote_path);
        }
        coverage.hit("zero_copy_s3_writes");
        return inner->writeObject(object, mode, attributes, buf_size, write_settings);
    }

    void removeObjectIfExists(const DB::StoredObject & object) override
    {
        recordDelete(object.remote_path);
        inner->removeObjectIfExists(object);
    }

    void removeObjectsIfExist(
        const DB::StoredObjects & objects,
        DB::StoredObjects * successful_objects = nullptr) override
    {
        for (const auto & obj : objects)
            recordDelete(obj.remote_path);
        inner->removeObjectsIfExist(objects, successful_objects);
    }

    DB::ObjectMetadata getObjectMetadata(const std::string & path, bool with_tags) const override
    {
        return inner->getObjectMetadata(path, with_tags);
    }

    std::optional<DB::ObjectMetadata> tryGetObjectMetadata(const std::string & path, bool with_tags) const override
    {
        return inner->tryGetObjectMetadata(path, with_tags);
    }

    void listObjects(const std::string & path, DB::RelativePathsWithMetadata & children, size_t max_keys) const override
    {
        inner->listObjects(path, children, max_keys);
    }

    bool existsOrHasAnyChild(const std::string & path) const override
    {
        return inner->existsOrHasAnyChild(path);
    }

    void copyObject(
        const DB::StoredObject & object_from,
        const DB::StoredObject & object_to,
        const DB::ReadSettings & read_settings,
        const DB::WriteSettings & write_settings,
        std::optional<DB::ObjectAttributes> object_to_attributes = {}) override
    {
        checkReadSafety(object_from.remote_path);
        {
            std::lock_guard lock(oracle->mu);
            ++oracle->total_writes;
            oracle->live_blobs.insert(object_to.remote_path);
            oracle->deleted_blobs.erase(object_to.remote_path);
        }
        inner->copyObject(object_from, object_to, read_settings, write_settings, object_to_attributes);
    }

    void shutdown() override { inner->shutdown(); }
    void startup() override { inner->startup(); }

    DB::ReadSettings patchSettings(const DB::ReadSettings & read_settings) const override
    {
        return inner->patchSettings(read_settings);
    }

    DB::ObjectStoragePtr cloneImpl() const override
    {
        return std::make_shared<SimZeroCopyObjectStorage>(
            inner->getDiskName(), inner->getCommonKeyPrefix(), oracle, coverage);
    }

private:
    void checkReadSafety(const std::string & key) const
    {
        std::lock_guard lock(oracle->mu);
        ++oracle->total_reads;
        if (oracle->deleted_blobs.contains(key))
        {
            ++oracle->use_after_delete_violations;
            if (oracle->first_violation.empty())
                oracle->first_violation = "ZERO_COPY_USE_AFTER_DELETE: read deleted object '" + key + "'";
        }
        coverage.hit("zero_copy_s3_reads");
    }

    void recordDelete(const std::string & key)
    {
        std::lock_guard lock(oracle->mu);
        ++oracle->total_deletes;
        oracle->live_blobs.erase(key);
        oracle->deleted_blobs.insert(key);
        coverage.hit("zero_copy_s3_deletes");
    }

    std::shared_ptr<DB::LocalObjectStorage> inner;
    std::shared_ptr<OracleState> oracle;
    CoverageTracker & coverage;
};

}

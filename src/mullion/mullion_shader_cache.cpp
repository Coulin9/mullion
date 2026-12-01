#include "mullion_shader_cache.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include "winemetal.h"

#include <atomic>
#ifdef MULLION_NATIVE
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mullion {

ShaderCache &
ShaderCache::getInstance(WMTMetalVersion version) {
  static mullion::mutex mutex;
  static std::unordered_map<WMTMetalVersion, std::unique_ptr<ShaderCache>> caches;

  std::lock_guard<mullion::mutex> lock(mutex);
  auto iter = caches.find(version);
  if (iter == caches.end()) {
    auto inserted = caches.insert({version, std::make_unique<ShaderCache>(version)});
    return *inserted.first->second;
  }
  return *iter->second;
}

#ifdef MULLION_NATIVE
namespace {

std::string
JsonEscape(const std::string &in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (unsigned char c : in) {
    switch (c) {
    case '"':  out += "\\\""; break;
    case '\\': out += "\\\\"; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
        out += buf;
      } else {
        out += static_cast<char>(c);
      }
      break;
    }
  }
  return out;
}

bool
EnsurePrivateDirChain(const std::string &abs_dir) {
  if (abs_dir.empty() || abs_dir[0] != '/')
    return false;
  std::string cur;
  size_t pos = 0;
  while (pos < abs_dir.size()) {
    size_t next = abs_dir.find('/', pos + 1);
    cur = (next == std::string::npos) ? abs_dir : abs_dir.substr(0, next);
    if (!cur.empty() && cur != "/") {
      if (mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST)
        return false;
    }
    if (next == std::string::npos)
      break;
    pos = next;
  }
  struct stat st;
  return stat(abs_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void
WriteCacheMetaJson(const std::string &rel_or_abs_dir, const env::CacheIdentity &id) {
  std::string abs_dir = rel_or_abs_dir;
  while (abs_dir.size() > 1 && abs_dir.back() == '/')
    abs_dir.pop_back();
  if (abs_dir.empty())
    return;
  if (abs_dir[0] != '/') {
    char user_cache[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, user_cache, sizeof(user_cache));
    if (!len || len > sizeof(user_cache))
      return;
    std::string base = user_cache;
    while (base.size() > 1 && base.back() == '/')
      base.pop_back();
    abs_dir = base + "/" + abs_dir;
  }
  if (!EnsurePrivateDirChain(abs_dir))
    return;

  std::string json = "{\n"
                     "  \"schemaVersion\": 1,\n"
                     "  \"backend\": \"mullion\",\n"
                     "  \"gameKey\": \"" + JsonEscape(id.key) + "\",\n"
                     "  \"displayName\": \"" + JsonEscape(id.display_name) + "\",\n"
                     "  \"executable\": \"" + JsonEscape(id.display_name) + "\",\n";
  if (!id.steam_app_id.empty())
    json += "  \"steamAppId\": \"" + JsonEscape(id.steam_app_id) + "\",\n";
  json += "  \"updatedAt\": " + std::to_string(static_cast<long long>(std::time(nullptr))) + "\n}\n";

  char tmp_suffix[64];
  std::snprintf(tmp_suffix, sizeof(tmp_suffix), "/.meta.json.tmp.%ld", static_cast<long>(getpid()));
  const std::string tmp_path = abs_dir + tmp_suffix;
  const std::string final_path = abs_dir + "/meta.json";
  int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0)
    return;
  const char *p = json.data();
  size_t remaining = json.size();
  bool ok = true;
  while (remaining > 0) {
    ssize_t n = write(fd, p, remaining);
    if (n <= 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    p += n;
    remaining -= static_cast<size_t>(n);
  }
  if (close(fd) != 0)
    ok = false;
  if (!ok || rename(tmp_path.c_str(), final_path.c_str()) != 0)
    unlink(tmp_path.c_str());
}

} // namespace
#endif

std::string
ShaderCacheDirectory() {
  if (env::getEnvVar("MULLION_SHADER_CACHE") == "0")
    return {};
  if (auto path = env::getEnvVar("MULLION_SHADER_CACHE_PATH"); !path.empty() && path.starts_with("/"))
    return path.ends_with('/') ? path : path + "/";
#ifdef MULLION_NATIVE
  auto id = env::getCacheIdentity();
  return str::format("brinewell-shader-cache/mullion/", id.key, "/");
#else
  // Mullion's shaders differ from stock DXMT's at the same AIRCONV_VERSION, so the caches never share a directory
  auto exe = env::getExeName();
  if (exe.empty())
    exe = "default";
  return str::format("mullion/", exe, "/");
#endif
}

void
InitializeMetalCachePath() {
  static std::atomic<bool> configured{false};
  if (configured.exchange(true, std::memory_order_acq_rel))
    return;
  if (env::getEnvVar("MULLION_USE_DEFAULT_METAL_CACHE") == "1" ||
      env::getEnvVar("MULLION_SHADER_CACHE") == "0")
    return;
#ifdef MULLION_NATIVE
  auto dir = ShaderCacheDirectory();
  if (dir.empty())
    return;
  auto id = env::getCacheIdentity();
  WriteCacheMetaJson(dir, id);
  auto metal_cache_path = dir + "metal";
#else
  auto exe = env::getExeName();
  if (exe.empty())
    exe = "default";
  auto metal_cache_path = str::format("mullion/", exe, "/com.apple.metal");
#endif
  if (!WMTSetMetalShaderCachePath(metal_cache_path.c_str())) {
    Logger::warn(str::format("Failed to set Metal cache path (", metal_cache_path, "), fallback to system default"));
  } else {
    Logger::info(str::format("Metal cache path set to ", metal_cache_path));
  }
}

ShaderReflection
ReadShaderReflection(sm50_shader_t shader, const MTL_SHADER_REFLECTION &reflection) {
  ShaderReflection read{reflection};
  read.arguments.resize(size_t(reflection.NumConstantBuffers) + reflection.NumArguments);
  if (!read.arguments.empty())
    SM50GetArgumentsInfo(shader, read.arguments.data(), read.arguments.data() + reflection.NumConstantBuffers);
  return read;
}

namespace {
// the reflection's size, then those of the stages' parts of it: they share its bytes, so one of them can grow and
// leave the whole's size as it was
constexpr uint32_t kReflectionLayout[] = {
    sizeof(MTL_SHADER_REFLECTION),           sizeof(MTL_TESSELLATOR_REFLECTION), sizeof(MTL_GEOMETRY_SHADER_REFLECTION),
    sizeof(MTL_POST_TESSELLATOR_REFLECTION), sizeof(MTL_PIXEL_SHADER_REFLECTION)
};
// a stored reflection: this, the reflection, its arguments, and the SHA-1 of all three. the sizes tell a record of
// another layout from this one, and the digest a damaged one
struct ReflectionRecord {
  char magic[8];
  uint32_t layout[std::size(kReflectionLayout)];
  uint32_t argument_size;
  uint32_t arguments;
};
constexpr char kReflectionMagic[] = "SM50REFL";
static_assert(sizeof(kReflectionMagic) - 1 == sizeof(ReflectionRecord::magic));

Sha1Digest
ReflectionKey(const Sha1Digest &shader) {
  Sha1HashState h;
  h.update(kReflectionMagic, sizeof(kReflectionMagic));
  h.update(shader);
  return h.final();
}

constexpr char kArchivedMagic[] = "ARCHIVED";

Sha1Digest
ArchivedKey(const Sha1Digest &pipeline) {
  Sha1HashState h;
  h.update(kArchivedMagic, sizeof(kArchivedMagic));
  h.update(pipeline);
  return h.final();
}
} // namespace

bool
ShaderCache::isArchived(const Sha1Digest &pipeline) {
  if (!scache_reader_)
    return false;
  {
    std::shared_lock lock(archived_mutex_);
    if (archived_.contains(pipeline))
      return true;
  }
  if (!getReader().get(ArchivedKey(pipeline)))
    return false;
  std::unique_lock lock(archived_mutex_);
  archived_.insert(pipeline);
  return true;
}

void
ShaderCache::setArchived(const Sha1Digest &pipeline) {
  if (!scache_writer_)
    return;
  {
    std::unique_lock lock(archived_mutex_);
    if (!archived_.insert(pipeline).second)
      return;
  }
  char held = 1;
  getWriter().set(ArchivedKey(pipeline), WMT::MakeDispatchData(&held, sizeof(held)));
}

bool
ShaderCache::getReflection(const Sha1Digest &shader, ShaderReflection &reflection) {
  if (!scache_reader_)
    return false;
  {
    std::shared_lock lock(reflections_mutex_);
    if (auto found = reflections_.find(shader); found != reflections_.end()) {
      reflection = found->second;
      return true;
    }
  }
  WMT::Reference<WMT::DispatchData> stored;
  if (auto reader = getReader())
    stored = reader.get(ReflectionKey(shader));
  if (!stored)
    return false;
  std::string bytes(stored.getBytes(nullptr, 0), '\0');
  stored.getBytes(bytes.data(), bytes.size());
  ReflectionRecord record;
  if (bytes.size() < sizeof(record) + sizeof(Sha1Digest))
    return false;
  memcpy(&record, bytes.data(), sizeof(record));
  size_t body = bytes.size() - sizeof(Sha1Digest);
  if (memcmp(record.magic, kReflectionMagic, sizeof(record.magic)) ||
      memcmp(record.layout, kReflectionLayout, sizeof(record.layout)) ||
      record.argument_size != sizeof(MTL_SM50_SHADER_ARGUMENT) ||
      body != sizeof(record) + sizeof(MTL_SHADER_REFLECTION) +
                  uint64_t(record.arguments) * sizeof(MTL_SM50_SHADER_ARGUMENT) ||
      memcmp(Sha1HashState::compute(bytes.data(), body).data, bytes.data() + body, sizeof(Sha1Digest)))
    return false;
  ShaderReflection read;
  memcpy(&read.reflection, bytes.data() + sizeof(record), sizeof(read.reflection));
  if (size_t(read.reflection.NumConstantBuffers) + read.reflection.NumArguments != record.arguments)
    return false;
  read.arguments.resize(record.arguments);
  if (record.arguments)
    memcpy(read.arguments.data(), bytes.data() + sizeof(record) + sizeof(read.reflection),
           record.arguments * sizeof(MTL_SM50_SHADER_ARGUMENT));
  reflection = read;
  std::unique_lock lock(reflections_mutex_);
  reflections_.emplace(shader, std::move(read));
  return true;
}

void
ShaderCache::setReflection(const Sha1Digest &shader, const ShaderReflection &reflection) {
  if (!scache_reader_)
    return;
  {
    std::unique_lock lock(reflections_mutex_);
    if (!reflections_.emplace(shader, reflection).second)
      return;
  }
  ReflectionRecord record{{}, {}, sizeof(MTL_SM50_SHADER_ARGUMENT), uint32_t(reflection.arguments.size())};
  memcpy(record.magic, kReflectionMagic, sizeof(record.magic));
  memcpy(record.layout, kReflectionLayout, sizeof(record.layout));
  std::string bytes(reinterpret_cast<const char *>(&record), sizeof(record));
  bytes.append(reinterpret_cast<const char *>(&reflection.reflection), sizeof(reflection.reflection));
  bytes.append(reinterpret_cast<const char *>(reflection.arguments.data()),
               reflection.arguments.size() * sizeof(MTL_SM50_SHADER_ARGUMENT));
  auto digest = Sha1HashState::compute(bytes.data(), bytes.size());
  bytes.append(reinterpret_cast<const char *>(digest.data), sizeof(digest));
  if (auto writer = getWriter())
    writer.set(ReflectionKey(shader), WMT::MakeDispatchData(bytes.data(), bytes.size()));
}

ShaderCache::ShaderCache(WMTMetalVersion metal_version) {
  auto path = ShaderCacheDirectory();
  if (path.empty())
    return;
  path += str::format("shaders_", (unsigned int)metal_version, ".db");
  scache_writer_ = WMT::CacheWriter::alloc_init(path.c_str(), kMullionShaderCacheVersion);
  scache_reader_ = WMT::CacheReader::alloc_init(path.c_str(), kMullionShaderCacheVersion);
}

} // namespace mullion
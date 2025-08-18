// Protocol Buffers - Google's data interchange format
// Copyright 2008 Google Inc.  All rights reserved.
// https://developers.google.com/protocol-buffers/
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
// copyright notice, this list of conditions and the following disclaimer
// in the documentation and/or other materials provided with the
// distribution.
//     * Neither the name of Google Inc. nor the names of its
// contributors may be used to endorse or promote products derived from
// this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

// Author: kenton@google.com (Kenton Varda)
//  Based on original Protocol Buffers design by
//  Sanjay Ghemawat, Jeff Dean, and others.

#include "google/protobuf/message.h"

#include <iostream>
#include <stack>

#include "absl/base/casts.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/absl_check.h"
#include "absl/log/absl_log.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/descriptor.pb.h"
#include "google/protobuf/generated_message_reflection.h"
#include "google/protobuf/generated_message_tctable_impl.h"
#include "google/protobuf/generated_message_util.h"
#include "google/protobuf/io/coded_stream.h"
#include "google/protobuf/io/zero_copy_stream_impl.h"
#include "google/protobuf/map_field.h"
#include "google/protobuf/map_field_inl.h"
#include "google/protobuf/parse_context.h"
#include "google/protobuf/reflection_internal.h"
#include "google/protobuf/reflection_ops.h"
#include "google/protobuf/unknown_field_set.h"
#include "google/protobuf/wire_format.h"
#include "google/protobuf/wire_format_lite.h"
#include "google/protobuf/dynamic_message.h"
#include "xxhash.h"

// Must be included last.
#include "google/protobuf/port_def.inc"

namespace google {
namespace protobuf {
namespace internal {

// TODO(gerbens) make this factorized better. This should not have to hop
// to reflection. Currently uses GeneratedMessageReflection and thus is
// defined in generated_message_reflection.cc
void RegisterFileLevelMetadata(const DescriptorTable* descriptor_table);

// Helper function to extract type name from Any type_url
std::string ExtractTypeNameFromUrl(const std::string& type_url) {
  size_t last_slash = type_url.find_last_of('/');
  if (last_slash != std::string::npos && last_slash + 1 < type_url.length()) {
    return type_url.substr(last_slash + 1);
  }
  return type_url; // Fallback to full URL if parsing fails
}

// Helper function to hash a single field value
uint64_t HashFieldValue(const Reflection* reflection, const Message& message, 
                       const FieldDescriptor* field, int index = -1) {
  switch (field->cpp_type()) {
    case FieldDescriptor::CPPTYPE_MESSAGE:
      if (index >= 0) {
        const Message& sub_message = reflection->GetRepeatedMessage(message, field, index);
        return sub_message.GetCachedHashValue();
      } else if (reflection->HasField(message, field)) {
        const Message& sub_message = reflection->GetMessage(message, field);
        return sub_message.GetCachedHashValue();
      }
      return 0;
    case FieldDescriptor::CPPTYPE_INT32:{
      int32_t val = index >= 0 ? reflection->GetRepeatedInt32(message, field, index)
                       : reflection->GetInt32(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_INT64:{
      int64_t val = index >= 0 ? reflection->GetRepeatedInt64(message, field, index)
                       : reflection->GetInt64(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_UINT32:{
      uint32_t val = index >= 0 ? reflection->GetRepeatedUInt32(message, field, index)
                       : reflection->GetUInt32(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_UINT64:{
      uint64_t val = index >= 0 ? reflection->GetRepeatedUInt64(message, field, index)
                       : reflection->GetUInt64(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_DOUBLE:{
      double val = index >= 0 ? reflection->GetRepeatedDouble(message, field, index)
                       : reflection->GetDouble(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_FLOAT:{
      float val = index >= 0 ? reflection->GetRepeatedFloat(message, field, index)
                       : reflection->GetFloat(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_BOOL:{
      bool val = index >= 0 ? reflection->GetRepeatedBool(message, field, index)
                       : reflection->GetBool(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_ENUM:{
      int32_t val = index >= 0 ? reflection->GetRepeatedEnumValue(message, field, index)
                       : reflection->GetEnumValue(message, field);
      return XXH64(&val, sizeof(val), 0);
    }
    case FieldDescriptor::CPPTYPE_STRING:{
      std::string val = index >= 0 ? reflection->GetRepeatedString(message, field, index)
                       : reflection->GetString(message, field);
      return XXH64(val.data(), val.size(), 0);
    }
    default:{
      if(index >= 0){
        std::string serialized_message;
        reflection->GetRepeatedMessage(message, field, index).SerializeToString(&serialized_message);
        return XXH64(serialized_message.data(), serialized_message.size(), 0);
      } else if (reflection->HasField(message, field)){
        std::string serialized_message;
        reflection->GetMessage(message, field).SerializeToString(&serialized_message);
        return XXH64(serialized_message.data(), serialized_message.size(), 0);
      }
    }
  }
}

// Helper function to hash a value from RepeatedFieldAccessor
uint64_t HashAccessorValue(const internal::RepeatedFieldAccessor::Value* value, 
                          FieldDescriptor::CppType cpp_type) {
  switch (cpp_type) {
    case FieldDescriptor::CPPTYPE_MESSAGE: {
      const Message* sub_message = static_cast<const Message*>(value);
      return sub_message->GetCachedHashValue();
    }
    case FieldDescriptor::CPPTYPE_STRING: {
      const std::string* string_value = static_cast<const std::string*>(value);
      return XXH64(string_value->data(), string_value->size(), 0);
    }
    case FieldDescriptor::CPPTYPE_INT64: {
      const int64_t* int64_value = static_cast<const int64_t*>(value);
      return XXH64(int64_value, sizeof(*int64_value), 0);
    }
    case FieldDescriptor::CPPTYPE_INT32: {
      const int32_t* int32_value = static_cast<const int32_t*>(value);
      return XXH64(int32_value, sizeof(*int32_value), 0);
    }
    case FieldDescriptor::CPPTYPE_UINT64: {
      const uint64_t* uint64_value = static_cast<const uint64_t*>(value);
      return XXH64(uint64_value, sizeof(*uint64_value), 0);
    }
    case FieldDescriptor::CPPTYPE_UINT32: {
      const uint32_t* uint32_value = static_cast<const uint32_t*>(value);
      return XXH64(uint32_value, sizeof(*uint32_value), 0);
    }
    case FieldDescriptor::CPPTYPE_DOUBLE: {
      const double* double_value = static_cast<const double*>(value);
      return XXH64(double_value, sizeof(*double_value), 0);
    }
    case FieldDescriptor::CPPTYPE_FLOAT: {
      const float* float_value = static_cast<const float*>(value);
      return XXH64(float_value, sizeof(*float_value), 0);
    }
    case FieldDescriptor::CPPTYPE_BOOL: {
      const bool* bool_value = static_cast<const bool*>(value);
      return XXH64(bool_value, sizeof(*bool_value), 0);
    }
    case FieldDescriptor::CPPTYPE_ENUM: {
      const int32_t* enum_value = static_cast<const int32_t*>(value);
      return XXH64(enum_value, sizeof(*enum_value), 0);
    }
    default:
      std::string serialized_message;
      static_cast<const Message*>(value)->SerializeToString(&serialized_message);
      return XXH64(serialized_message.data(), serialized_message.size(), 0);
  }
}

}  // namespace internal

using internal::DownCast;
using internal::ReflectionOps;
using internal::WireFormat;
using internal::WireFormatLite;

void Message::MergeFrom(const Message& from) {
  auto* class_to = GetClassData();
  auto* class_from = from.GetClassData();
  auto* merge_to_from = class_to ? class_to->merge_to_from : nullptr;
  if (class_to == nullptr || class_to != class_from) {
    merge_to_from = [](Message& to, const Message& from) {
      ReflectionOps::Merge(from, &to);
    };
  }
  merge_to_from(*this, from);
  
  ClearCachedHashValue();
}

void Message::CheckTypeAndMergeFrom(const MessageLite& other) {
  MergeFrom(*DownCast<const Message*>(&other));
}

void Message::CopyFrom(const Message& from) {
  if (&from == this) return;

  auto* class_to = GetClassData();
  auto* class_from = from.GetClassData();
  auto* copy_to_from = class_to ? class_to->copy_to_from : nullptr;

  if (class_to == nullptr || class_to != class_from) {
    const Descriptor* descriptor = GetDescriptor();
    ABSL_CHECK_EQ(from.GetDescriptor(), descriptor)
        << ": Tried to copy from a message with a different type. "
           "to: "
        << descriptor->full_name()
        << ", "
           "from: "
        << from.GetDescriptor()->full_name();
    copy_to_from = [](Message& to, const Message& from) {
      ReflectionOps::Copy(from, &to);
    };
  }
  copy_to_from(*this, from);
}

void Message::CopyWithSourceCheck(Message& to, const Message& from) {
  // Fail if "from" is a descendant of "to" as such copy is not allowed.
  ABSL_DCHECK(!internal::IsDescendant(to, from))
      << "Source of CopyFrom cannot be a descendant of the target.";

  to.Clear();
  to.GetClassData()->merge_to_from(to, from);
}

std::string Message::GetTypeName() const {
  return GetDescriptor()->full_name();
}

void Message::Clear() { ReflectionOps::Clear(this); }

bool Message::IsInitialized() const {
  return ReflectionOps::IsInitialized(*this);
}

void Message::FindInitializationErrors(std::vector<std::string>* errors) const {
  return ReflectionOps::FindInitializationErrors(*this, "", errors);
}

std::string Message::InitializationErrorString() const {
  std::vector<std::string> errors;
  FindInitializationErrors(&errors);
  return absl::StrJoin(errors, ", ");
}

void Message::CheckInitialized() const {
  ABSL_CHECK(IsInitialized())
      << "Message of type \"" << GetDescriptor()->full_name()
      << "\" is missing required fields: " << InitializationErrorString();
}

void Message::DiscardUnknownFields() {
  return ReflectionOps::DiscardUnknownFields(this);
}

const char* Message::_InternalParse(const char* ptr,
                                    internal::ParseContext* ctx) {
#if defined(PROTOBUF_USE_TABLE_PARSER_ON_REFLECTION)
  auto meta = GetMetadata();
  ptr = internal::TcParser::ParseLoop(this, ptr, ctx,
                                      meta.reflection->GetTcParseTable());

  return ptr;
#else
  return WireFormat::_InternalParse(this, ptr, ctx);
#endif
}

uint8_t* Message::_InternalSerialize(uint8_t* target,
                                     io::EpsCopyOutputStream* stream) const {
  return WireFormat::_InternalSerialize(*this, target, stream);
}

size_t Message::ByteSizeLong() const {
  size_t size = WireFormat::ByteSize(*this);
  SetCachedSize(internal::ToCachedSize(size));
  return size;
}

void Message::SetCachedSize(int /* size */) const {
  ABSL_LOG(FATAL) << "Message class \"" << GetDescriptor()->full_name()
                  << "\" implements neither SetCachedSize() nor ByteSize().  "
                     "Must implement one or the other.";
}

size_t Message::ComputeUnknownFieldsSize(
    size_t total_size, internal::CachedSize* cached_size) const {
  total_size += WireFormat::ComputeUnknownFieldsSize(
      _internal_metadata_.unknown_fields<UnknownFieldSet>(
          UnknownFieldSet::default_instance));
  cached_size->Set(internal::ToCachedSize(total_size));
  return total_size;
}

size_t Message::MaybeComputeUnknownFieldsSize(
    size_t total_size, internal::CachedSize* cached_size) const {
  if (PROTOBUF_PREDICT_FALSE(_internal_metadata_.have_unknown_fields())) {
    return ComputeUnknownFieldsSize(total_size, cached_size);
  }
  cached_size->Set(internal::ToCachedSize(total_size));
  return total_size;
}

size_t Message::SpaceUsedLong() const {
  return GetReflection()->SpaceUsedLong(*this);
}

uint64_t Message::GetInvariantPerBuild(uint64_t salt) {
  return salt;
}

// Hash computation methods implementation
uint64_t Message::ComputeHashValue() const {
  // Clear cached hash when computing new value
  ClearCachedHashValue();
  
  const Reflection* reflection = GetReflection();
  const Descriptor* descriptor = GetDescriptor();
  
  // Use a stable hash seed that's consistent across runs
  // This ensures deterministic hashing regardless of memory layout
  uint64_t hash = 0x9e3779b97f4a7c15; // xxhash seed
  
  // Hash the descriptor type
  hash = XXH64(descriptor->full_name().data(), descriptor->full_name().size(), hash);
  
  // Special handling for google.protobuf.Any type
  if (descriptor->full_name() == "google.protobuf.Any") {
    // For Any types, we need to hash the unpacked content to ensure consistency
    // This mimics TextFormat's approach of expanding Any messages
    const Reflection* reflection = GetReflection();
    const FieldDescriptor* type_url_field = descriptor->FindFieldByNumber(1);
    const FieldDescriptor* value_field = descriptor->FindFieldByNumber(2);
    
    if (type_url_field && value_field && 
        reflection->HasField(*this, type_url_field) && 
        reflection->HasField(*this, value_field)) {
      
      std::string type_url = reflection->GetString(*this, type_url_field);
      std::string serialized_value = reflection->GetString(*this, value_field);
      
      // Hash the type URL
      hash = XXH64(type_url.data(), type_url.size(), hash);
      
      // Try to parse and hash the unpacked message for consistency
      // This ensures that Any messages with same content produce same hash
      // regardless of serialization order in the value field
      try {
        // Create a temporary message from the serialized value
        DynamicMessageFactory factory;
        const Descriptor* value_descriptor = 
            factory.GetPrototype(descriptor)->GetDescriptor()->file()->pool()
                    ->FindMessageTypeByName(internal::ExtractTypeNameFromUrl(type_url));
        
        if (value_descriptor) {
          std::unique_ptr<Message> unpacked_message(
              factory.GetPrototype(value_descriptor)->New());
          
          if (unpacked_message->ParseFromString(serialized_value)) {
            // Hash the unpacked message content
            uint64_t unpacked_message_hash = unpacked_message->GetCachedHashValue();
            hash = XXH64(&unpacked_message_hash, sizeof(unpacked_message_hash), hash);
          } else {
            // If parsing fails, hash the raw serialized value
            hash = XXH64(serialized_value.data(), serialized_value.size(), hash);
          }
        } else {
          // If type not found, hash the raw serialized value
          hash = XXH64(serialized_value.data(), serialized_value.size(), hash);
        }
      } catch (...) {
        // If any error occurs, fall back to hashing the raw value
        hash = XXH64(serialized_value.data(), serialized_value.size(), hash);
      }
      
      // Skip normal field processing for Any types since we've handled them specially
      return hash;
    }
  }
  
  // Iterate through all fields and hash their values recursively
  std::vector<const FieldDescriptor*> fields;
  reflection->ListFields(*this, &fields);
  
  // Sort fields by field number to ensure consistent order
  // Use stable_sort for deterministic ordering across runs
  std::stable_sort(fields.begin(), fields.end(), 
                   [](const FieldDescriptor* a, const FieldDescriptor* b) {
                     if (a->number() != b->number()) {
                       return a->number() < b->number();  // Primary: field number
                     }
                     // Secondary: field name for stability when field numbers are equal
                     return a->name() < b->name();
                   });
  
  for (const FieldDescriptor* field : fields) {
    // Hash field number and type
    uint32_t field_number = field->number();
    uint32_t field_type = field->type();
    hash = XXH64(&field_number, sizeof(field_number), hash);
    hash = XXH64(&field_type, sizeof(field_type), hash);
    
    if (field->is_repeated()) {
      // Handle repeated fields using RepeatedFieldAccessor for consistent access
      const internal::RepeatedFieldAccessor* accessor = reflection->RepeatedFieldAccessor(field);
      void* repeated_field_data = reflection->RepeatedFieldData(const_cast<Message*>(this), field,
                                                               field->cpp_type(), 
                                                               field->message_type());
      int size = accessor->Size(repeated_field_data);
      hash = XXH64(&size, sizeof(size), hash);
      
      if (field->is_map()) {
        // For map fields, use RepeatedFieldAccessor to access the underlying repeated field
        // Note: Map order is NOT guaranteed by RepeatedFieldAccessor, so we must sort for consistent hashing
        std::vector<std::pair<uint64_t, uint64_t>> map_entries;
        
        // Get key and value field descriptors
        const Descriptor* map_entry_desc = field->message_type();
        const FieldDescriptor* key_field = map_entry_desc->field(0);   // key field
        const FieldDescriptor* value_field = map_entry_desc->field(1); // value field
        
        // Iterate through the repeated field using the accessor
        for (int i = 0; i < size; ++i) {
          internal::RepeatedFieldAccessor::Value scratch_space;
          const internal::RepeatedFieldAccessor::Value* entry_value = 
              accessor->Get(repeated_field_data, i, &scratch_space);
          
          // Cast to Message to access key and value fields
          const Message* map_entry = static_cast<const Message*>(entry_value);
          const Reflection* entry_reflection = map_entry->GetReflection();
          
          // Hash key and value using the existing HashFieldValue helper
          uint64_t key_hash = internal::HashFieldValue(entry_reflection, *map_entry, key_field);
          uint64_t value_hash = internal::HashFieldValue(entry_reflection, *map_entry, value_field);
          
          map_entries.emplace_back(key_hash, value_hash);
        }
        
        // Sort map entries by key hash for consistent ordering
        // This is CRITICAL because RepeatedFieldAccessor does not guarantee map order
        std::stable_sort(map_entries.begin(), map_entries.end(),
                        [](const auto& a, const auto& b) {
                          if (a.first != b.first) {
                            return a.first < b.first;  // Primary: key hash
                          }
                          return a.second < b.second;  // Secondary: value hash
                        });
        
        // Hash sorted map entries
        for (const auto& entry : map_entries) {
          hash = XXH64(&entry.first, sizeof(entry.first), hash);
          hash = XXH64(&entry.second, sizeof(entry.second), hash);
        }
      } else {
        // Handle regular repeated fields (non-map) using RepeatedFieldAccessor
        for (int i = 0; i < size; ++i) {
          internal::RepeatedFieldAccessor::Value scratch_space;
          const internal::RepeatedFieldAccessor::Value* field_value = 
              accessor->Get(repeated_field_data, i, &scratch_space);
          
          // Use the simplified HashAccessorValue helper
          uint64_t hash_value = internal::HashAccessorValue(field_value, field->cpp_type());
          hash = XXH64(&hash_value, sizeof(hash_value), hash);
        }
      }
    } else {
      // Handle singular fields
      uint64_t field_value = internal::HashFieldValue(reflection, *this, field);
      hash = XXH64(&field_value, sizeof(field_value), hash);
    }
  }
  
  // Hash unknown fields if present
  if (_internal_metadata_.have_unknown_fields()) {
    const UnknownFieldSet& unknown_fields = reflection->GetUnknownFields(*this);
    // Use field count and space used for unknown fields hash
    uint32_t field_count = unknown_fields.field_count();
    uint64_t space_used = unknown_fields.SpaceUsedLong();
    hash = XXH64(&field_count, sizeof(field_count), hash);
    hash = XXH64(&space_used, sizeof(space_used), hash);
  }
  
  return hash;
}

uint64_t Message::GetCachedHashValue() const {
  if (!hash_cached_) {
    cached_hash_value_ = ComputeHashValue();
    hash_cached_ = true;
  }
  return cached_hash_value_;
}

void Message::ClearCachedHashValue() const {
  hash_cached_ = false;
  cached_hash_value_ = 0;
}

bool Message::HasCachedHashValue() const {
  return hash_cached_;
}

void Message::SetCachedHashValue(uint64_t hash_value) const {
  cached_hash_value_ = hash_value;
  hash_cached_ = true;
}
  
namespace internal {
void* CreateSplitMessageGeneric(Arena* arena, const void* default_split,
                                size_t size, const void* message,
                                const void* default_message) {
  ABSL_DCHECK_NE(message, default_message);
  void* split =
      (arena == nullptr) ? ::operator new(size) : arena->AllocateAligned(size);
  memcpy(split, default_split, size);
  return split;
}
}  // namespace internal

// =============================================================================
// MessageFactory

MessageFactory::~MessageFactory() {}

namespace {

class GeneratedMessageFactory final : public MessageFactory {
 public:
  static GeneratedMessageFactory* singleton();

  void RegisterFile(const google::protobuf::internal::DescriptorTable* table);
  void RegisterType(const Descriptor* descriptor, const Message* prototype);

  // implements MessageFactory ---------------------------------------
  const Message* GetPrototype(const Descriptor* type) override;

 private:
  const Message* FindInTypeMap(const Descriptor* type)
      ABSL_SHARED_LOCKS_REQUIRED(mutex_)
  {
    auto it = type_map_.find(type);
    if (it == type_map_.end()) return nullptr;
    return it->second;
  }

  const google::protobuf::internal::DescriptorTable* FindInFileMap(
      absl::string_view name) {
    auto it = files_.find(name);
    if (it == files_.end()) return nullptr;
    return *it;
  }

  struct DescriptorByNameHash {
    using is_transparent = void;
    size_t operator()(const google::protobuf::internal::DescriptorTable* t) const {
      return absl::HashOf(absl::string_view{t->filename});
    }

    size_t operator()(absl::string_view name) const {
      return absl::HashOf(name);
    }
  };
  struct DescriptorByNameEq {
    using is_transparent = void;
    bool operator()(const google::protobuf::internal::DescriptorTable* lhs,
                    const google::protobuf::internal::DescriptorTable* rhs) const {
      return lhs == rhs || (*this)(lhs->filename, rhs->filename);
    }
    bool operator()(absl::string_view lhs,
                    const google::protobuf::internal::DescriptorTable* rhs) const {
      return (*this)(lhs, rhs->filename);
    }
    bool operator()(const google::protobuf::internal::DescriptorTable* lhs,
                    absl::string_view rhs) const {
      return (*this)(lhs->filename, rhs);
    }
    bool operator()(absl::string_view lhs, absl::string_view rhs) const {
      return lhs == rhs;
    }
  };

  // Only written at static init time, so does not require locking.
  absl::flat_hash_set<const google::protobuf::internal::DescriptorTable*,
                      DescriptorByNameHash, DescriptorByNameEq>
      files_;

  absl::Mutex mutex_;
  absl::flat_hash_map<const Descriptor*, const Message*> type_map_
      ABSL_GUARDED_BY(mutex_);
};

GeneratedMessageFactory* GeneratedMessageFactory::singleton() {
  static auto instance =
      internal::OnShutdownDelete(new GeneratedMessageFactory);
  return instance;
}

void GeneratedMessageFactory::RegisterFile(
    const google::protobuf::internal::DescriptorTable* table) {
  if (!files_.insert(table).second) {
    ABSL_LOG(FATAL) << "File is already registered: " << table->filename;
  }
}

void GeneratedMessageFactory::RegisterType(const Descriptor* descriptor,
                                           const Message* prototype) {
  ABSL_DCHECK_EQ(descriptor->file()->pool(), DescriptorPool::generated_pool())
      << "Tried to register a non-generated type with the generated "
         "type registry.";

  // This should only be called as a result of calling a file registration
  // function during GetPrototype(), in which case we already have locked
  // the mutex.
  mutex_.AssertHeld();
  if (!type_map_.try_emplace(descriptor, prototype).second) {
    ABSL_DLOG(FATAL) << "Type is already registered: "
                     << descriptor->full_name();
  }
}


const Message* GeneratedMessageFactory::GetPrototype(const Descriptor* type) {
  {
    absl::ReaderMutexLock lock(&mutex_);
    const Message* result = FindInTypeMap(type);
    if (result != nullptr) return result;
  }

  // If the type is not in the generated pool, then we can't possibly handle
  // it.
  if (type->file()->pool() != DescriptorPool::generated_pool()) return nullptr;

  // Apparently the file hasn't been registered yet.  Let's do that now.
  const internal::DescriptorTable* registration_data =
      FindInFileMap(type->file()->name());
  if (registration_data == nullptr) {
    ABSL_DLOG(FATAL) << "File appears to be in generated pool but wasn't "
                        "registered: "
                     << type->file()->name();
    return nullptr;
  }

  absl::WriterMutexLock lock(&mutex_);

  // Check if another thread preempted us.
  const Message* result = FindInTypeMap(type);
  if (result == nullptr) {
    // Nope.  OK, register everything.
    internal::RegisterFileLevelMetadata(registration_data);
    // Should be here now.
    result = FindInTypeMap(type);
  }

  if (result == nullptr) {
    ABSL_DLOG(FATAL) << "Type appears to be in generated pool but wasn't "
                     << "registered: " << type->full_name();
  }

  return result;
}

}  // namespace

MessageFactory* MessageFactory::generated_factory() {
  return GeneratedMessageFactory::singleton();
}

void MessageFactory::InternalRegisterGeneratedFile(
    const google::protobuf::internal::DescriptorTable* table) {
  GeneratedMessageFactory::singleton()->RegisterFile(table);
}

void MessageFactory::InternalRegisterGeneratedMessage(
    const Descriptor* descriptor, const Message* prototype) {
  GeneratedMessageFactory::singleton()->RegisterType(descriptor, prototype);
}


namespace {
template <typename T>
T* GetSingleton() {
  static T singleton;
  return &singleton;
}
}  // namespace

const internal::RepeatedFieldAccessor* Reflection::RepeatedFieldAccessor(
    const FieldDescriptor* field) const {
  ABSL_CHECK(field->is_repeated());
  switch (field->cpp_type()) {
#define HANDLE_PRIMITIVE_TYPE(TYPE, type) \
  case FieldDescriptor::CPPTYPE_##TYPE:   \
    return GetSingleton<internal::RepeatedFieldPrimitiveAccessor<type> >();
    HANDLE_PRIMITIVE_TYPE(INT32, int32_t)
    HANDLE_PRIMITIVE_TYPE(UINT32, uint32_t)
    HANDLE_PRIMITIVE_TYPE(INT64, int64_t)
    HANDLE_PRIMITIVE_TYPE(UINT64, uint64_t)
    HANDLE_PRIMITIVE_TYPE(FLOAT, float)
    HANDLE_PRIMITIVE_TYPE(DOUBLE, double)
    HANDLE_PRIMITIVE_TYPE(BOOL, bool)
    HANDLE_PRIMITIVE_TYPE(ENUM, int32_t)
#undef HANDLE_PRIMITIVE_TYPE
    case FieldDescriptor::CPPTYPE_STRING:
      switch (field->options().ctype()) {
        default:
        case FieldOptions::STRING:
          return GetSingleton<internal::RepeatedPtrFieldStringAccessor>();
      }
      break;
    case FieldDescriptor::CPPTYPE_MESSAGE:
      if (field->is_map()) {
        return GetSingleton<internal::MapFieldAccessor>();
      } else {
        return GetSingleton<internal::RepeatedPtrFieldMessageAccessor>();
      }
  }
  ABSL_LOG(FATAL) << "Should not reach here.";
  return nullptr;
}

namespace internal {
template <>
#if defined(_MSC_VER) && (_MSC_VER >= 1800)
// Note: force noinline to workaround MSVC compiler bug with /Zc:inline, issue
// #240
PROTOBUF_NOINLINE
#endif
    Message*
    GenericTypeHandler<Message>::NewFromPrototype(const Message* prototype,
                                                  Arena* arena) {
  return prototype->New(arena);
}
template <>
#if defined(_MSC_VER) && (_MSC_VER >= 1800)
// Note: force noinline to workaround MSVC compiler bug with /Zc:inline, issue
// #240
PROTOBUF_NOINLINE
#endif
    Arena*
    GenericTypeHandler<Message>::GetOwningArena(Message* value) {
  return value->GetOwningArena();
}

template void InternalMetadata::DoClear<UnknownFieldSet>();
template void InternalMetadata::DoMergeFrom<UnknownFieldSet>(
    const UnknownFieldSet& other);
template void InternalMetadata::DoSwap<UnknownFieldSet>(UnknownFieldSet* other);
template Arena* InternalMetadata::DeleteOutOfLineHelper<UnknownFieldSet>();
template UnknownFieldSet*
InternalMetadata::mutable_unknown_fields_slow<UnknownFieldSet>();

}  // namespace internal

}  // namespace protobuf
}  // namespace google

#include "google/protobuf/port_undef.inc"

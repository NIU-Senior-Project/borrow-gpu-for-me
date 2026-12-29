#pragma once

#include <filesystem>
#include <functional>
#include <string>

#include "bgfm/node.hpp"
#include "bgfm/types.hpp"

namespace bgfm {

// Ed25519 public keys are accepted only as a single key type/base64/comment-free line.
void validate_dev_shell_public_key(const std::string& public_key);
void validate_dev_shell_config(const NodeConfig& config);

// Serializes grant issue, lease/cancel/final state transitions and the separate
// sshd forced-command process. The callback runs while an exclusive fd lock is held.
void with_dev_shell_authorization(const NodeConfig& config, const std::string& job_id,
                                  const std::function<void()>& action);

// The issuance function takes this lock itself and re-reads persistent job metadata.
DevShellGrant issue_dev_shell_grant(const NodeConfig& config, const JobRecord& job,
                                    const std::string& public_key);
void revoke_dev_shell_grants(const NodeConfig& config, const std::string& job_id = {});

// Called only by the sshd forced-command form of bgfm-node-agent. This consumes the
// one-time grant and replaces the process with a fixed-argv `podman exec`.
[[noreturn]] void enter_dev_shell(const NodeConfig& config, const std::string& grant_id);

}  // namespace bgfm

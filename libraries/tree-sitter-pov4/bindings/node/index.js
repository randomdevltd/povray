// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Peter Hurst
const root = require("path").join(__dirname, "..", "..");

module.exports = require("node-gyp-build")(root);

try {
  module.exports.nodeTypeInfo = require("../../src/node-types.json");
} catch (_) {}

/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the “Software”), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <vector>

#include <zstd.h>

#include <dwarfs/synchronized.h>

namespace dwarfs::internal {

class zstd_context_manager;

class zstd_scoped_context {
  friend class zstd_context_manager;

 public:
  ~zstd_scoped_context();

  zstd_scoped_context(zstd_scoped_context&&) = default;
  zstd_scoped_context& operator=(zstd_scoped_context&&) = default;

  ZSTD_CCtx* get() const { return ctx_; }

 private:
  explicit zstd_scoped_context(zstd_context_manager* mgr);

  zstd_context_manager* mgr_;
  ZSTD_CCtx* ctx_;
};

class zstd_context_manager {
  friend class zstd_scoped_context;

 public:
  zstd_context_manager() = default;

  zstd_scoped_context make_context() { return zstd_scoped_context(this); }

 private:
  struct context_pool {
    context_pool() = default;
    context_pool(context_pool const&) = delete;
    context_pool& operator=(context_pool const&) = delete;

    ~context_pool() {
      for (auto ctx : contexts) {
        ZSTD_freeCCtx(ctx);
      }
    }

    ZSTD_CCtx* acquire() {
      if (contexts.empty()) {
        return ZSTD_createCCtx();
      }
      auto ctx = contexts.back();
      contexts.pop_back();
      return ctx;
    }

    std::vector<ZSTD_CCtx*> contexts;
  };

  ZSTD_CCtx* acquire() { return pool_.lock()->acquire(); }

  void release(ZSTD_CCtx* ctx) { pool_.lock()->contexts.push_back(ctx); }

  synchronized<context_pool> pool_;
};

inline zstd_scoped_context::zstd_scoped_context(zstd_context_manager* mgr)
    : mgr_{mgr}
    , ctx_{mgr_->acquire()} {}

inline zstd_scoped_context::~zstd_scoped_context() { mgr_->release(ctx_); }

} // namespace dwarfs::internal

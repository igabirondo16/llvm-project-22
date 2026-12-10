//===- LoopSampleBuilder.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Builds one LoopSample per *source* loop -- its IR fragments (main-vector /
// epilogue-vector / scalar-remainder), their static features and IR2Vec
// embeddings, and their group-level live-ins. Shared by LoopSamplePrinterPass
// (training-data dump) and, in future, MLLoopUnrollPass (live inference), so
// the two can never drift apart. See LoopSamplePrinterPass.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEBUILDER_H
#define LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEBUILDER_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/IR2Vec.h"
#include "llvm/Transforms/Scalar/LoopGraphBuilder.h"
#include "llvm/Transforms/Scalar/LoopFeaturePrinter.h"
#include "llvm/Transforms/Scalar/Perfograph/GraphBuilder.h"
#include <array>
#include <optional>
#include <string>

namespace llvm {

class DominatorTree;
class Loop;
class LoopInfo;
class ScalarEvolution;
class TargetTransformInfo;

namespace hedatu {

/// Which role an IR loop plays in the fragment of a source loop it
/// implements -- see LoopIDStamper.h's HedatuLoopRole* constants, which
/// this mirrors (LoopVectorize stamps those; a loop with no role stamp at
/// all was never vectorized and is Scalar).
enum class FragmentRole : uint8_t { MainVector, EpilogueVector, Scalar };
constexpr unsigned NumRoles = 3;

/// One IR loop implementing (part of) a source loop.
struct FragmentSample {
  /// Valid only until the function is transformed -- LoopSamplePrinterPass
  /// must finish reading it (e.g. getNumBlocks()) before anything mutates
  /// the function.
  Loop *L = nullptr;
  /// Sum of Emb->getBBVector(*BB) over L->blocks(); empty if built without
  /// a vocabulary.
  ir2vec::Embedding BodySum;
  /// Count of non-debug, non-pseudo instructions summed into BodySum.
  unsigned NumInstrs = 0;
  /// computeFeatures(*L, SE, TTI); see LoopFeaturePrinter.h.
  FeatureRow Features;
  /// computeUnrollFeatures(*L, SE, TTI, *UA); empty when buildLoopSamples
  /// got no UnrollFeatureAnalyses.
  FeatureRow UnrollFeatures;
};

/// Identifies which source loop instance a LoopSample is for.
struct LoopKey {
  /// hedatu.loop.id's "<path>:<line>:<col>" (see LoopIDStamper.h) when
  /// Stamped; otherwise a full-path "<path>:<line>:<col>" fallback computed
  /// the same way, or a synthetic, always-unique string when the loop has
  /// no usable location at all.
  std::string HedatuID;
  /// getHedatuLoopOrigin's pre-inline function name; empty when Unstamped.
  std::string OriginFunction;
  /// Serialized inlinedAt chain of the loop's start DILocation
  /// ("file:line:col@file:line:col@..."); empty when the loop (or its
  /// current occurrence) is not itself inlined.
  std::string InlinedAt;
  bool Stamped = false;
};

/// One source loop: its IR fragments, one slot per FragmentRole, plus
/// group-level context that spans all of them.
struct LoopSample {
  LoopKey Key;
  /// Indexed by FragmentRole -- the slot IS the role. Always go through
  /// fragment(), never a raw index.
  std::array<std::optional<FragmentSample>, NumRoles> Fragments;
  /// Sum of Emb->getInstVector() over every live-in instruction (see
  /// buildLoopSamples); empty without a vocabulary.
  ir2vec::Embedding LiveInSum;
  unsigned NumLiveInInsts = 0;
  unsigned NumLiveInArgs = 0;
  /// Set when two IR loops in this group claimed the same role; the first
  /// one seen is kept and a warning is printed.
  bool Ambiguous = false;
  /// The ProGraML-style graph of the fragments plus the vectorizer's glue
  /// between them (see LoopGraphBuilder.h); built only when
  /// buildLoopSamples gets LoopGraphOptions.
  std::optional<LoopGraph> Graph;
  /// The PERFOGRAPH-style graph of the same fragments (see
  /// Perfograph/GraphBuilder.h): the fragment loops plus the blocks between
  /// them, with constant values, array shapes, loop roles and hints, SCEV
  /// trip counts and recurrences, and icmp predicates; built only when
  /// buildLoopSamples gets perfograph::BuilderOptions.
  std::optional<perfograph::Graph> Perfograph;

  std::optional<FragmentSample> &fragment(FragmentRole R) {
    return Fragments[static_cast<unsigned>(R)];
  }
  const std::optional<FragmentSample> &fragment(FragmentRole R) const {
    return Fragments[static_cast<unsigned>(R)];
  }
};

/// Asks buildLoopSamples to also build each sample's Graph.
struct LoopGraphOptions {
  const DominatorTree &DT;
  /// Keep every node's printed IR (LoopGraph::FullText).
  bool WithFullText = false;
};

/// Builds one LoopSample per source loop in \p LI's function: groups every
/// innermost IR loop by (hedatu.loop.id, origin function, inlinedAt chain)
/// -- or a location-based fallback, or a unique key, see LoopKey -- slots
/// each into its FragmentRole (from getHedatuLoopRole; unstamped loops are
/// Scalar), and computes group-level live-ins over the union of a group's
/// fragments.
///
/// \p Emb may be null: all embedding work (BodySum, LiveInSum) is then
/// skipped and left empty, for feature-only runs that have no vocabulary.
/// \p Dim must be \p Emb's vocabulary dimension; ignored when \p Emb is
/// null.
///
/// Every sample is fully computed before this returns -- nothing is lazy,
/// so a caller (e.g. MLLoopUnrollPass) can snapshot an entire function
/// before transforming any of its loops.
///
/// \p TTI is forwarded to computeFeatures for the tti_throughput_cost /
/// tti_size_cost features.
///
/// \p UA, when given, also fills each fragment's UnrollFeatures
/// (computeUnrollFeatures); null leaves them empty, as for callers that
/// predate them (MLLoopUnrollPass). Doing so MODIFIES the function: each
/// fragment loop is put into loop-simplify + LCSSA form first, exactly as
/// LoopUnrollPass::run does before its own cost analysis -- after every
/// other feature and embedding was computed, so those are unaffected.
/// DominatorTree, LoopInfo and ScalarEvolution are kept up to date.
///
/// \p Graphs, when given, also builds each sample's Graph, before \p UA's
/// loop-simplify + LCSSA so the graph shows the IR every other feature was
/// computed on. Read-only.
///
/// \p Perfographs, when given, also builds each sample's Perfograph from the
/// same fragments, at the same point. Read-only.
///
/// LoopSample is large (it holds up to 3 FeatureRows plus embeddings), so
/// the returned vector has no inline storage -- SmallVector<LoopSample, 0>
/// -- to avoid SmallVector's default-inline-size static assertion and to
/// not oversize every caller's stack frame.
LLVM_ABI SmallVector<LoopSample, 0> buildLoopSamples(LoopInfo &LI,
                                                     ScalarEvolution &SE,
                                                     const ir2vec::Embedder *Emb,
                                                  unsigned Dim,
                                                  const TargetTransformInfo &TTI,
                                                  const UnrollFeatureAnalyses *UA = nullptr,
                                                  const LoopGraphOptions *Graphs = nullptr,
                                                  const perfograph::BuilderOptions *Perfographs = nullptr);

} // namespace hedatu
} // namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_LOOPSAMPLEBUILDER_H

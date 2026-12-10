//===- Writers.h - Graph serialization --------------------------*- C++ -*-===//

#ifndef PERFOGRAPH_WRITERS_H
#define PERFOGRAPH_WRITERS_H

#include "llvm/Transforms/Scalar/Perfograph/Graph.h"

namespace llvm {
class raw_ostream;
} // namespace llvm

namespace perfograph {

// Node-link JSON: {"name", "nodes": [...], "edges": [...]}.
void writeJSON(const Graph &G, llvm::raw_ostream &OS);

// The same object on one line, without a trailing newline, for embedding in
// a JSON Lines row (LoopSamplePrinterPass's "perfograph" field).
void writeCompactJSON(const Graph &G, llvm::raw_ostream &OS);

// Graphviz, using the colour scheme of the PERFOGRAPH/ProGraML papers.
void writeDOT(const Graph &G, llvm::raw_ostream &OS);

} // namespace perfograph

#endif // PERFOGRAPH_WRITERS_H

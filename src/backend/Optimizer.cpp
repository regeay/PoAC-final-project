// Middle-end optimizations.
//
// The IR the front end produces is in alloca form and full of work that only
// a machine would do; this stage rewrites it in place before the back end
// lowers it:
//
//   - the control flow is simplified: branches on constants become jumps,
//     a block with one predecessor is merged into it, and jumps through
//     empty blocks go straight to their target;
//   - the allocas of scalar locals become SSA values (mem2reg), which
//     removes the load/store traffic of every plain variable;
//   - instructions are combined: constants are folded, identities are
//     applied, a condition that was widened and compared against zero
//     becomes the condition again, and constant addresses become constants;
//   - equal values are computed once (GVN), which includes loads that are
//     repeated in one block;
//   - what nothing can read is removed.
//
// The passes leave IR of the same dialect behind: types do not change, so
// the result prints and re-parses, and clang accepts it too.

#include "backend/Backend.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/IR.h"

namespace backend {

namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// True when an instruction that is still in a block uses the value.
bool hasLiveUses(const ir::Value *v) {
  for (const ir::Use &use : v->uses)
    if (use.user->isLive())
      return true;
  return false;
}

const ir::ConstantInt *constantOf(const ir::Value *v) {
  return v && v->vkind == ir::ValueKind::ConstantInt
             ? static_cast<const ir::ConstantInt *>(v)
             : nullptr;
}

// Puts an instruction before `before` in its block.
void insertBefore(ir::Instruction *inst, ir::Instruction *before) {
  auto &insts = before->parent->insts;
  insts.insert(std::find(insts.begin(), insts.end(), before), inst);
  inst->parent = before->parent;
}

// Replaces the instruction by `to` and removes it.
void replaceInstruction(ir::Module &module, ir::Instruction *inst,
                        ir::Value *to) {
  ir::replaceAllUsesWith(inst, to);
  module.eraseInstruction(inst);
}

// Removes a block from its function.  The instructions are unlinked; the
// block itself stays owned by the module.
void eraseBlock(ir::Function *fn, ir::Block *block) {
  for (ir::Instruction *inst : block->insts) {
    inst->dropAllReferences();
    inst->parent = nullptr;
  }
  block->insts.clear();
  fn->blocks.erase(std::find(fn->blocks.begin(), fn->blocks.end(), block));
}

// The blocks the terminator can reach, duplicates removed.
std::vector<ir::Block *> successorsOf(const ir::Instruction *term) {
  std::vector<ir::Block *> out(term->blocks.begin(), term->blocks.end());
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// The predecessors of every block, one entry per branch edge.
std::map<ir::Block *, std::vector<ir::Block *>>
predecessorEdges(ir::Function *fn) {
  std::map<ir::Block *, std::vector<ir::Block *>> preds;
  for (ir::Block *block : fn->blocks) {
    ir::Instruction *term = block->terminator();
    if (!term)
      continue;
    for (ir::Block *succ : term->blocks)
      preds[succ].push_back(block);
  }
  return preds;
}

// Rewrites the operands of a phi node in place.
void setPhiEntries(ir::Instruction *phi, std::vector<ir::Value *> operands,
                   std::vector<ir::Block *> blocks) {
  phi->dropAllReferences();
  phi->operands = std::move(operands);
  phi->blocks = std::move(blocks);
  for (size_t i = 0; i < phi->operands.size(); ++i)
    phi->operands[i]->addUse(phi, static_cast<unsigned>(i));
}

// Expands the entry that a phi node has for `from` into one entry per edge
// that reaches `from`, all carrying the same value: the value dominates
// `from`, so it is available on each of those edges too.  Two edges that
// share a predecessor share one entry.
void retargetPhi(ir::Instruction *phi, ir::Block *from,
                 const std::vector<ir::Block *> &edges) {
  std::vector<ir::Value *> operands;
  std::vector<ir::Block *> blocks;
  for (size_t i = 0; i < phi->operands.size(); ++i) {
    if (phi->blocks[i] != from) {
      operands.push_back(phi->operands[i]);
      blocks.push_back(phi->blocks[i]);
      continue;
    }
    for (ir::Block *pred : edges) {
      if (std::find(blocks.begin(), blocks.end(), pred) == blocks.end()) {
        operands.push_back(phi->operands[i]);
        blocks.push_back(pred);
      }
    }
  }
  setPhiEntries(phi, std::move(operands), std::move(blocks));
}

// Phi nodes keep one entry per edge that reaches their block.  Edges that
// are gone take theirs with them, and a block several switch cases reach
// keeps one entry: the values of those edges are one in well-formed IR.
void scrubPhis(ir::Function *fn) {
  const std::map<ir::Block *, std::vector<ir::Block *>> preds =
      predecessorEdges(fn);
  for (ir::Block *block : fn->blocks) {
    const auto at = preds.find(block);
    std::set<ir::Block *> edges;
    if (at != preds.end())
      edges.insert(at->second.begin(), at->second.end());
    for (ir::Instruction *inst : block->insts) {
      if (inst->op != ir::Opcode::Phi)
        break;
      std::vector<ir::Value *> operands;
      std::vector<ir::Block *> blocks;
      std::set<ir::Block *> seen;
      for (size_t i = 0; i < inst->operands.size(); ++i) {
        ir::Block *from = inst->blocks[i];
        if (!edges.count(from) || !seen.insert(from).second)
          continue;
        operands.push_back(inst->operands[i]);
        blocks.push_back(from);
      }
      if (operands.size() != inst->operands.size())
        setPhiEntries(inst, std::move(operands), std::move(blocks));
    }
  }
}

// ---------------------------------------------------------------------------
// Control flow
// ---------------------------------------------------------------------------

bool simplifyCFG(ir::Function *fn, ir::Module &module) {
  bool changed = false;
  // Each round eliminates at least one conditional branch or one block.
  for (;;) {
    bool progress = false;
    ir::removeUnreachableBlocks(fn);
    scrubPhis(fn);

    // Branches on a constant, and branches with both ways alike.
    for (ir::Block *block : fn->blocks) {
      ir::Instruction *term = block->terminator();
      if (!term || term->op != ir::Opcode::CondBr)
        continue;
      const ir::ConstantInt *cond = constantOf(term->operand(0));
      if (!cond && term->blocks[0] != term->blocks[1])
        continue;
      ir::Instruction *br =
          module.createInstruction(ir::Opcode::Br, module.voidTy);
      br->blocks = {term->blocks[cond && !cond->value ? 1 : 0]};
      replaceInstruction(module, term, nullptr); // no one uses a branch
      block->insts.push_back(br);
      br->parent = block;
      progress = true;
    }
    // Remove stale phi inputs before merging. Otherwise the removed edge
    // and the retargeted edge can appear to have the same predecessor.
    if (progress) {
      changed = true;
      continue;
    }

    // Keep the incoming edges current as blocks disappear. Rebuilding the
    // whole graph after each individual merge is quadratic on long chains.
    auto preds = predecessorEdges(fn);

    // Merge a block reached only by an unconditional jump into its predecessor.
    for (size_t i = 1; i < fn->blocks.size(); ++i) {
      ir::Block *block = fn->blocks[i];
      const auto at = preds.find(block);
      if (at == preds.end() || at->second.size() != 1)
        continue;
      ir::Block *pred = at->second[0];
      if (pred == block)
        continue; // an endless loop on its own
      ir::Instruction *term = pred->terminator();
      if (!term || term->op != ir::Opcode::Br || term->blocks[0] != block)
        continue;
      // The phis of the block have one incoming value; they are that value.
      // Anything else means the predecessor has a choice to make.
      bool mergeable = true;
      std::vector<ir::Instruction *> phis;
      for (ir::Instruction *inst : block->insts) {
        if (inst->op != ir::Opcode::Phi)
          break;
        if (inst->operands.size() != 1) {
          mergeable = false;
          break;
        }
        phis.push_back(inst);
      }
      if (!mergeable)
        continue;
      for (ir::Instruction *phi : phis)
        replaceInstruction(module, phi, phi->operand(0));
      // The phis of the successors now come from the predecessor.
      for (ir::Block *succ : successorsOf(block->terminator())) {
        auto &edges = preds.at(succ);
        std::replace(edges.begin(), edges.end(), block, pred);
        for (ir::Instruction *inst : succ->insts) {
          if (inst->op != ir::Opcode::Phi)
            break;
          retargetPhi(inst, block, {pred});
        }
      }
      replaceInstruction(module, pred->terminator(), nullptr);
      pred->insts.insert(pred->insts.end(), block->insts.begin(),
                         block->insts.end());
      for (ir::Instruction *inst : block->insts)
        inst->parent = pred;
      for (ir::Block *&succ : pred->terminator()->blocks)
        if (succ == block)
          succ = pred; // the block's own loop now belongs to its predecessor
      block->insts.clear();
      fn->blocks.erase(fn->blocks.begin() + static_cast<long>(i));
      --i;
      progress = true;
    }
    if (progress) {
      changed = true;
      continue;
    }

    // An empty block that only jumps lets the predecessors jump directly.
    for (size_t i = 1; i < fn->blocks.size(); ++i) {
      ir::Block *block = fn->blocks[i];
      if (block->insts.size() != 1)
        continue;
      ir::Instruction *term = block->terminator();
      if (!term || term->op != ir::Opcode::Br)
        continue;
      ir::Block *target = term->blocks[0];
      if (target == block)
        continue; // a loop that cannot end; keep the block
      const auto at = preds.find(block);
      if (at == preds.end())
        continue; // nothing reaches it
      // What the phis of the target take from each edge into the block has
      // to stay apart: a predecessor that already reaches the target with
      // a value of its own cannot take this block's value over too, and a
      // phi node has no room for the two.
      bool phiCollision = false;
      for (ir::Instruction *inst : target->insts) {
        if (inst->op != ir::Opcode::Phi)
          break;
        for (ir::Block *pred : at->second)
          if (std::find(inst->blocks.begin(), inst->blocks.end(), pred) !=
              inst->blocks.end()) {
            phiCollision = true;
            break;
          }
        if (phiCollision)
          break;
      }
      if (phiCollision)
        continue;
      // The phis of the target take one entry per edge into the block.
      for (ir::Instruction *inst : target->insts) {
        if (inst->op != ir::Opcode::Phi)
          break;
        retargetPhi(inst, block, at->second);
      }
      for (ir::Block *pred : at->second) {
        auto &destinations = pred->terminator()->blocks;
        std::replace(destinations.begin(), destinations.end(), block, target);
      }
      auto &edges = preds.at(target);
      edges.erase(std::remove(edges.begin(), edges.end(), block), edges.end());
      edges.insert(edges.end(), at->second.begin(), at->second.end());
      eraseBlock(fn, block);
      --i;
      progress = true;
    }
    if (!progress)
      break;
    changed = true;
  }
  scrubPhis(fn);
  return changed;
}

// ---------------------------------------------------------------------------
// Dominators
// ---------------------------------------------------------------------------

// The dominator tree and the dominance frontiers of the reachable blocks.
struct Dominators {
  std::vector<ir::Block *> order; // reverse postorder
  std::map<ir::Block *, ir::Block *> idom;
  std::map<ir::Block *, std::vector<ir::Block *>> children;
  std::map<ir::Block *, std::set<ir::Block *>> frontiers;

  bool reachable(ir::Block *block) const { return idom.count(block) != 0; }
};

void computeDominators(ir::Function *fn, Dominators &out) {
  out.order = ir::reachableBlocks(fn);
  std::map<ir::Block *, size_t> index;
  for (size_t i = 0; i < out.order.size(); ++i)
    index[out.order[i]] = i;
  if (out.order.empty())
    return;

  out.idom.clear();
  out.children.clear();
  out.frontiers.clear();
  out.idom[out.order[0]] = out.order[0]; // the entry dominates itself

  // The immediate dominators, in rounds until they all agree (Cooper,
  // Harvey, Kennedy).  A block is picked up once its first processed
  // predecessor has one.
  const std::map<ir::Block *, std::vector<ir::Block *>> edges =
      predecessorEdges(fn);
  auto intersect = [&](ir::Block *a, ir::Block *b) {
    while (a != b) {
      while (index[a] > index[b])
        a = out.idom[a];
      while (index[b] > index[a])
        b = out.idom[b];
    }
    return a;
  };
  for (bool progress = true; progress;) {
    progress = false;
    for (size_t i = 1; i < out.order.size(); ++i) {
      ir::Block *block = out.order[i];
      ir::Block *newIdom = nullptr;
      const auto at = edges.find(block);
      if (at != edges.end())
        for (ir::Block *pred : at->second) {
          if (!out.idom.count(pred))
            continue; // not processed yet
          newIdom = newIdom ? intersect(newIdom, pred) : pred;
        }
      if (newIdom && out.idom[block] != newIdom) {
        out.idom[block] = newIdom;
        progress = true;
      }
    }
  }
  for (auto &entry : out.idom)
    if (entry.first != entry.second)
      out.children[entry.second].push_back(entry.first);

  // The frontiers (Cytron): a join point is in the frontier of every block
  // its predecessors are dominated by, up to its immediate dominator.
  for (auto &entry : edges) {
    if (entry.second.size() < 2 || !out.idom.count(entry.first))
      continue;
    for (ir::Block *pred : entry.second) {
      if (!out.idom.count(pred))
        continue;
      for (ir::Block *runner = pred; runner != out.idom[entry.first];
           runner = out.idom[runner])
        out.frontiers[runner].insert(entry.first);
    }
  }
}

// ---------------------------------------------------------------------------
// mem2reg: the allocas of scalar locals become SSA values
// ---------------------------------------------------------------------------

// True when the alloca holds one scalar that is only loaded and stored.
bool promotableAlloca(const ir::Instruction *alloca) {
  if (!alloca->srcTy->isInt() || alloca->srcTy->bits == 0 ||
      alloca->srcTy->bits > 64)
    return false;
  for (const ir::Use &use : alloca->uses) {
    if (!use.user->isLive())
      continue;
    const ir::Instruction *user = use.user;
    if (user->op == ir::Opcode::Load && use.index == 0)
      continue;
    if (user->op == ir::Opcode::Store && use.index == 1)
      continue;
    return false;
  }
  return true;
}

// Rewrites one promotable alloca into SSA form.  Phis are placed at the
// join points of the stores (Cytron), and a walk over the dominator tree
// renames: every load becomes the value that reaches it, every store
// disappears.
void promoteAlloca(ir::Module &module, ir::Instruction *alloca,
                   const Dominators &dom) {
  // Where the phis go: the dominance frontier of the stores, and of the
  // phis themselves, until that closes.
  std::map<ir::Block *, ir::Instruction *> phiOf;
  {
    std::set<ir::Block *> placed;
    std::vector<ir::Block *> work;
    for (ir::Block *block : dom.order)
      for (ir::Instruction *inst : block->insts)
        if (inst->op == ir::Opcode::Store && inst->operand(1) == alloca &&
            placed.insert(block).second)
          work.push_back(block);
    while (!work.empty()) {
      ir::Block *block = work.back();
      work.pop_back();
      const auto at = dom.frontiers.find(block);
      if (at == dom.frontiers.end())
        continue;
      for (ir::Block *frontier : at->second) {
        if (phiOf.count(frontier) || !dom.reachable(frontier))
          continue;
        ir::Instruction *phi =
            module.createInstruction(ir::Opcode::Phi, alloca->srcTy);
        frontier->insts.insert(frontier->insts.begin(), phi);
        phi->parent = frontier;
        phiOf[frontier] = phi;
        work.push_back(frontier);
      }
    }
  }

  ir::Value *zero = module.getInt(alloca->srcTy, 0);
  std::vector<ir::Value *> defs;       // the value that reaches this point
  std::vector<ir::Instruction *> dead; // the loads and stores to erase

  std::function<void(ir::Block *)> visit;
  visit = [&](ir::Block *block) {
    const size_t depth = defs.size();
    const auto phi = phiOf.find(block);
    if (phi != phiOf.end())
      defs.push_back(phi->second);
    for (ir::Instruction *inst : block->insts) {
      if (phi != phiOf.end() && inst == phi->second)
        continue; // the phi itself is the value from here on
      if (inst->op == ir::Opcode::Load && inst->operand(0) == alloca) {
        ir::replaceAllUsesWith(inst, defs.empty() ? zero : defs.back());
        dead.push_back(inst);
      } else if (inst->op == ir::Opcode::Store && inst->operand(1) == alloca) {
        defs.push_back(inst->operand(0));
        dead.push_back(inst);
      }
    }
    ir::Instruction *term = block->terminator();
    if (term)
      for (ir::Block *succ : term->blocks) {
        const auto target = phiOf.find(succ);
        if (target == phiOf.end())
          continue;
        ir::Instruction *phiInst = target->second;
        if (std::find(phiInst->blocks.begin(), phiInst->blocks.end(), block) !=
            phiInst->blocks.end())
          continue; // this edge already has its entry
        phiInst->operands.push_back(defs.empty() ? zero : defs.back());
        phiInst->blocks.push_back(block);
        phiInst->operands.back()->addUse(
            phiInst, static_cast<unsigned>(phiInst->operands.size() - 1));
      }
    const auto children = dom.children.find(block);
    if (children != dom.children.end())
      for (ir::Block *child : children->second)
        visit(child);
    defs.resize(depth);
  };
  if (!dom.order.empty())
    visit(dom.order[0]);

  for (ir::Instruction *inst : dead)
    module.eraseInstruction(inst);
}

void promoteMemToReg(ir::Function *fn, ir::Module &module) {
  Dominators dom;
  computeDominators(fn, dom);
  std::vector<ir::Instruction *> allocas;
  for (ir::Block *block : fn->blocks)
    for (ir::Instruction *inst : block->insts)
      if (inst->op == ir::Opcode::Alloca && promotableAlloca(inst))
        allocas.push_back(inst);
  for (ir::Instruction *alloca : allocas)
    promoteAlloca(module, alloca, dom);
}

// ---------------------------------------------------------------------------
// Instruction combining
// ---------------------------------------------------------------------------

// The value of "x <pred> x", or -1 when it depends on x.
int compareOfEqualOperands(ir::CmpPred pred) {
  switch (pred) {
  case ir::CmpPred::EQ:
  case ir::CmpPred::UGE:
  case ir::CmpPred::ULE:
  case ir::CmpPred::SGE:
  case ir::CmpPred::SLE:
    return 1;
  case ir::CmpPred::NE:
  case ir::CmpPred::UGT:
  case ir::CmpPred::ULT:
  case ir::CmpPred::SGT:
  case ir::CmpPred::SLT:
    return 0;
  }
  return -1;
}

// One instruction; true when it changed something.
bool combineInstruction(ir::Module &module, ir::Instruction *inst) {
  using ir::Opcode;

  // "ret void", "br" and "unreachable" have nothing to work on.
  if (inst->operands.empty())
    return false;

  // A phi node with all values alike is that value; one with a single
  // incoming edge is its value too.
  if (inst->op == Opcode::Phi && !inst->operands.empty()) {
    ir::Value *same = inst->operand(0);
    for (ir::Value *operand : inst->operands)
      if (operand != same) {
        same = nullptr;
        break;
      }
    if (!same && inst->operands.size() == 1)
      same = inst->operand(0);
    if (same) {
      replaceInstruction(module, inst, same);
      return true;
    }
    return false;
  }

  // A cast to the type the value already has.
  if (inst->isCast() && inst->type == inst->operand(0)->type) {
    replaceInstruction(module, inst, inst->operand(0));
    return true;
  }

  // Constant arithmetic and casts.
  if (const ir::ConstantInt *value = constantOf(inst->operand(0))) {
    ir::Constant *folded = nullptr;
    if (inst->isCast())
      folded = ir::foldCast(module, inst->op, value, inst->type);
    else if (inst->op == Opcode::ICmp)
      if (const ir::ConstantInt *other = constantOf(inst->operand(1)))
        folded = ir::foldICmp(module, inst->pred, value, other);
    if (folded) {
      replaceInstruction(module, inst, folded);
      return true;
    }
  }

  switch (inst->op) {
  case Opcode::GetElementPtr: {
    // A constant position in a global object is a constant address.
    std::vector<int64_t> indices;
    bool allConstant = true;
    for (unsigned i = 1; i < inst->operands.size(); ++i) {
      const ir::ConstantInt *index = constantOf(inst->operand(i));
      if (!index) {
        allConstant = false;
        break;
      }
      indices.push_back(index->sval());
    }
    if (!allConstant)
      return false;
    int64_t offset = ir::gepConstantOffset(inst->srcTy, indices);
    ir::Value *base = inst->operand(0);
    if (base->vkind == ir::ValueKind::ConstantExpr) {
      const auto *expr = static_cast<const ir::ConstantExpr *>(base);
      offset += expr->offset;
      base = expr->global;
    }
    if (base->vkind != ir::ValueKind::Global)
      return false;
    const auto *global = static_cast<const ir::GlobalVariable *>(base);
    replaceInstruction(
        module, inst,
        module.getGlobalOffset(
            inst->type, const_cast<ir::GlobalVariable *>(global), offset));
    return true;
  }
  case Opcode::ICmp: {
    ir::Value *lhs = inst->operand(0);
    ir::Value *rhs = inst->operand(1);
    // "x <pred> x".
    if (lhs == rhs) {
      const int result = compareOfEqualOperands(inst->pred);
      if (result >= 0) {
        replaceInstruction(module, inst, module.getInt(module.i1Ty, result));
        return true;
      }
    }
    // The condition the front end makes of an if or a while:
    // "icmp ne (zext i1 %c), 0" is %c, and with eq it is the other way.
    ir::CmpPred pred = inst->pred;
    if (constantOf(rhs) && constantOf(rhs)->value == 0) {
      // the constant is where it belongs
    } else if (constantOf(lhs) && constantOf(lhs)->value == 0 &&
               !constantOf(rhs)) {
      std::swap(lhs, rhs);
      pred = ir::swapPredicate(pred);
    } else {
      return false;
    }
    if (lhs->vkind != ir::ValueKind::Instruction)
      return false;
    const auto *zext = static_cast<const ir::Instruction *>(lhs);
    if (zext->op != Opcode::ZExt || zext->operand(0)->type != module.i1Ty)
      return false;
    ir::Value *cond = zext->operand(0);
    if (pred == ir::CmpPred::NE) {
      replaceInstruction(module, inst, cond);
      return true;
    }
    if (pred == ir::CmpPred::EQ) {
      ir::Instruction *inverted =
          module.createInstruction(Opcode::Xor, module.i1Ty);
      inverted->initOperands({cond, module.getInt(module.i1Ty, 1)});
      insertBefore(inverted, inst);
      replaceInstruction(module, inst, inverted);
      return true;
    }
    return false;
  }
  case Opcode::Select: {
    if (const ir::ConstantInt *cond = constantOf(inst->operand(0))) {
      replaceInstruction(module, inst, inst->operand(cond->value ? 1 : 2));
      return true;
    }
    if (inst->operand(1) == inst->operand(2)) {
      replaceInstruction(module, inst, inst->operand(1));
      return true;
    }
    return false;
  }
  default:
    break;
  }

  if (!inst->isBinaryOp())
    return false;

  const ir::ConstantInt *lhs = constantOf(inst->operand(0));
  const ir::ConstantInt *rhs = constantOf(inst->operand(1));

  // Both sides constant.  A division by zero stays what it is: the program
  // may rely on what the machine then does.
  if (lhs && rhs) {
    if (ir::Constant *folded = ir::foldBinOp(module, inst->op, lhs, rhs)) {
      replaceInstruction(module, inst, folded);
      return true;
    }
    return false;
  }

  // The identities.  `other` is the operand that is not the constant, and
  // `left` says the constant is the first operand.
  auto identity = [&](ir::Value *other, const ir::ConstantInt *c, bool left) {
    const int64_t k = c->sval();
    ir::Value *zero = module.getInt(inst->type, 0);
    switch (inst->op) {
    case Opcode::Add:
    case Opcode::Or:
    case Opcode::Xor:
      if (k == 0)
        return other;
      break;
    case Opcode::Sub:
    case Opcode::Shl:
    case Opcode::LShr:
    case Opcode::AShr:
      // the left operand is the one that matters
      if (!left && k == 0)
        return other;
      break;
    case Opcode::Mul:
      if (k == 1)
        return other;
      if (k == 0)
        return zero;
      break;
    case Opcode::And:
      if (k == 0)
        return zero;
      if (k == -1)
        return other;
      break;
    case Opcode::SDiv:
    case Opcode::UDiv:
      if (!left && k == 1)
        return other;
      break;
    case Opcode::SRem:
    case Opcode::URem:
      if (!left && (k == 1 || (inst->op == Opcode::SRem && k == -1)))
        return zero; // the remainder is 0
      break;
    default:
      break;
    }
    return static_cast<ir::Value *>(nullptr);
  };
  if (rhs) {
    if (ir::Value *result = identity(inst->operand(0), rhs, false)) {
      replaceInstruction(module, inst, result);
      return true;
    }
  }
  // The constant on the left, where the order does not matter.
  if (lhs && (inst->op == Opcode::Add || inst->op == Opcode::Mul ||
              inst->op == Opcode::And || inst->op == Opcode::Or ||
              inst->op == Opcode::Xor)) {
    if (ir::Value *result = identity(inst->operand(1), lhs, true)) {
      replaceInstruction(module, inst, result);
      return true;
    }
  }
  // A power of two turns multiplication into a shift, and the unsigned
  // division and remainder of it into a shift and a mask.  The signed ones
  // keep their shape: rounding toward zero needs more than a shift, and
  // the back end does that with the constant it sees.
  if (rhs && rhs->value != 0 && (rhs->value & (rhs->value - 1)) == 0) {
    const unsigned shift = __builtin_ctzll(rhs->value);
    if (shift < inst->type->bits) {
      ir::Instruction *rewrite = nullptr;
      if (inst->op == Opcode::Mul)
        rewrite = module.createInstruction(Opcode::Shl, inst->type);
      else if (inst->op == Opcode::UDiv)
        rewrite = module.createInstruction(Opcode::LShr, inst->type);
      else if (inst->op == Opcode::URem)
        rewrite = module.createInstruction(Opcode::And, inst->type);
      if (rewrite) {
        if (inst->op == Opcode::URem)
          rewrite->initOperands(
              {inst->operand(0),
               module.getInt(inst->type, (uint64_t(1) << shift) - 1)});
        else
          rewrite->initOperands(
              {inst->operand(0), module.getInt(inst->type, shift)});
        insertBefore(rewrite, inst);
        replaceInstruction(module, inst, rewrite);
        return true;
      }
    }
  }

  // The same operand twice.
  if (inst->operand(0) == inst->operand(1)) {
    switch (inst->op) {
    case Opcode::Sub:
    case Opcode::Xor:
      replaceInstruction(module, inst, module.getInt(inst->type, 0));
      return true;
    case Opcode::And:
    case Opcode::Or:
      replaceInstruction(module, inst, inst->operand(0));
      return true;
    default:
      break;
    }
  }
  return false;
}

// Applies the identities and folds until nothing changes.
bool combineInstructions(ir::Function *fn, ir::Module &module) {
  bool changed = false;
  for (unsigned round = 0; round < 16; ++round) {
    bool again = false;
    for (ir::Block *block : fn->blocks) {
      const std::vector<ir::Instruction *> snapshot(block->insts.begin(),
                                                    block->insts.end());
      for (ir::Instruction *inst : snapshot) {
        if (!inst->isLive())
          continue;
        if (combineInstruction(module, inst)) {
          again = true;
          changed = true;
        }
      }
    }
    if (!again)
      break;
  }
  return changed;
}

// ---------------------------------------------------------------------------
// GVN: equal values are computed once
// ---------------------------------------------------------------------------

// The object a pointer denotes, and where in it: a chain of bitcasts and
// getelementptr instructions with constant indices is followed, so that
// two pointers can be told apart.
struct Object {
  ir::Value *base = nullptr; // the object: an alloca, a global, or a value
  int64_t offset = 0;
  bool constant = true; // the offset is known
};

Object resolveObject(const ir::Value *pointer) {
  Object object;
  const ir::Value *v = pointer;
  for (;;) {
    if (v->vkind == ir::ValueKind::ConstantExpr) {
      const auto *expr = static_cast<const ir::ConstantExpr *>(v);
      object.offset += expr->offset;
      v = expr->global;
      break; // a global object
    }
    if (v->vkind != ir::ValueKind::Instruction)
      break;
    const auto *inst = static_cast<const ir::Instruction *>(v);
    if (inst->op == ir::Opcode::BitCast) {
      v = inst->operand(0);
      continue;
    }
    if (inst->op == ir::Opcode::GetElementPtr) {
      std::vector<int64_t> indices;
      bool allConstant = true;
      for (unsigned i = 1; i < inst->operands.size(); ++i) {
        const ir::ConstantInt *index = constantOf(inst->operand(i));
        if (!index) {
          allConstant = false;
          break;
        }
        indices.push_back(index->sval());
      }
      // A dynamic index loses the offset, not the underlying object.
      // In particular, a[i] can alias a[0] even for a non-escaping array.
      if (allConstant && object.constant)
        object.offset += ir::gepConstantOffset(inst->srcTy, indices);
      else
        object.constant = false;
      v = inst->operand(0);
      continue;
    }
    break;
  }
  object.base = const_cast<ir::Value *>(v);
  return object;
}

bool isAlloca(const ir::Value *v) {
  return v->vkind == ir::ValueKind::Instruction &&
         static_cast<const ir::Instruction *>(v)->op == ir::Opcode::Alloca;
}

bool isGlobalObject(const ir::Value *v) {
  return v->vkind == ir::ValueKind::Global;
}

// The instructions that compute the same value whenever their operands are
// the same, with nothing that can change in between.
bool valueNumberable(const ir::Instruction *inst) {
  return inst->isBinaryOp() || inst->op == ir::Opcode::ICmp ||
         inst->op == ir::Opcode::Select || inst->isCast() ||
         inst->op == ir::Opcode::GetElementPtr;
}

// The allocas whose address no call ever sees: calls leave their memory
// alone, whatever the callee does.  An address worked out from the alloca,
// through a chain of getelementptr and bitcast instructions, counts as the
// alloca's own: wherever such a chain ends up, its memory can be written.
void findNoEscape(ir::Function *fn, std::set<const ir::Instruction *> &out) {
  out.clear();
  for (ir::Block *block : fn->blocks) {
    for (ir::Instruction *inst : block->insts) {
      if (inst->op != ir::Opcode::Alloca || out.count(inst))
        continue;
      std::set<const ir::Value *> derived = {inst};
      for (bool grew = true; grew;) {
        grew = false;
        for (ir::Block *scanBlock : fn->blocks)
          for (ir::Instruction *scan : scanBlock->insts) {
            if ((scan->op == ir::Opcode::GetElementPtr ||
                 scan->op == ir::Opcode::BitCast) &&
                derived.count(scan->operand(0)) && derived.insert(scan).second)
              grew = true;
          }
      }
      bool safe = true;
      for (const ir::Value *address : derived) {
        for (const ir::Use &use : address->uses) {
          if (!use.user->isLive())
            continue;
          const ir::Instruction *user = use.user;
          bool userSafe = user->op == ir::Opcode::GetElementPtr ||
                          user->op == ir::Opcode::BitCast ||
                          (user->op == ir::Opcode::Load && use.index == 0) ||
                          (user->op == ir::Opcode::Store && use.index == 1);
          if (!userSafe && user->op == ir::Opcode::Call &&
              user->operand(0)->vkind == ir::ValueKind::Function) {
            const auto *callee =
                static_cast<const ir::Function *>(user->operand(0));
            userSafe = use.index == 1 &&
                       (callee->intrinsic() == ir::Intrinsic::MemSet ||
                        callee->intrinsic() == ir::Intrinsic::MemCpy ||
                        callee->intrinsic() == ir::Intrinsic::MemMove);
          }
          if (!userSafe) {
            safe = false;
            break;
          }
        }
        if (!safe)
          break;
      }
      if (safe)
        out.insert(inst);
    }
  }
}

class GVN {
public:
  GVN(ir::Module &module, const std::set<const ir::Instruction *> &noEscape)
      : module_(module), noEscape_(noEscape) {}

  void run(ir::Function *fn, const Dominators &dom) {
    if (dom.order.empty())
      return;
    process(dom.order[0], dom);
  }

private:
  // What a load reads, or what a store has written: the instruction that
  // made the value, or the stored value itself.
  struct Entry {
    std::string key;
    ir::Value *value;
    Object pointer;
    int64_t size;
  };

  // The text that names the value: constants by what they are, everything
  // else by itself.
  std::string valueKey(const ir::Value *v) const {
    char text[64];
    switch (v->vkind) {
    case ir::ValueKind::ConstantInt: {
      const auto *c = static_cast<const ir::ConstantInt *>(v);
      std::snprintf(text, sizeof text, "C%u:%lld",
                    static_cast<unsigned>(c->type->bits),
                    static_cast<long long>(c->sval()));
      return text;
    }
    case ir::ValueKind::ConstantExpr: {
      const auto *e = static_cast<const ir::ConstantExpr *>(v);
      std::snprintf(text, sizeof text, "E%p:%lld",
                    static_cast<const void *>(e->global),
                    static_cast<long long>(e->offset));
      return text;
    }
    case ir::ValueKind::ConstantZero:
    case ir::ValueKind::ConstantNull:
    case ir::ValueKind::ConstantUndef:
    case ir::ValueKind::ConstantPoison:
      std::snprintf(text, sizeof text, "K%d:%p", static_cast<int>(v->vkind),
                    static_cast<const void *>(v->type));
      return text;
    default:
      std::snprintf(text, sizeof text, "V%p", static_cast<const void *>(v));
      return text;
    }
  }

  // The instruction, by what it computes.  The flags of an arithmetic
  // instruction are part of what it computes: an "add nsw" may be poison
  // where a plain add is not.
  std::string keyOf(const ir::Instruction *inst) const {
    char head[80];
    std::snprintf(head, sizeof head, "%d:%p", static_cast<int>(inst->op),
                  static_cast<const void *>(inst->type));
    std::string key = head;
    if (inst->op == ir::Opcode::ICmp)
      key += ":" + std::to_string(static_cast<int>(inst->pred));
    if (inst->op == ir::Opcode::GetElementPtr)
      key += inst->hasFlag(ir::FlagInbounds) ? "i" : ":";
    if (inst->isBinaryOp() && inst->flags)
      key += ":f" + std::to_string(inst->flags);
    for (const ir::Value *operand : inst->operands)
      key += "|" + valueKey(operand);
    return key;
  }

  // What a load of `type` from `pointer` reads.
  std::string loadKey(const ir::Type *type, const ir::Value *pointer) const {
    char head[80];
    std::snprintf(head, sizeof head, "%d:%p|",
                  static_cast<int>(ir::Opcode::Load),
                  static_cast<const void *>(type));
    return head + valueKey(pointer);
  }

  // True when a write of `sizeA` bytes at `a` can touch the bytes at `b`.
  bool mayAlias(const Object &a, const Object &b, int64_t sizeA,
                int64_t sizeB) const {
    if (a.base != b.base) {
      // Two objects nothing else can name never overlap; a local object
      // that stays inside the function is never memory an argument points
      // at.  Everything else may overlap.
      const bool definiteA = isAlloca(a.base) || isGlobalObject(a.base);
      const bool definiteB = isAlloca(b.base) || isGlobalObject(b.base);
      if (definiteA && definiteB)
        return false;
      if (isAlloca(a.base) &&
          noEscape_.count(static_cast<const ir::Instruction *>(a.base)))
        return false;
      if (isAlloca(b.base) &&
          noEscape_.count(static_cast<const ir::Instruction *>(b.base)))
        return false;
      return true;
    }
    if (!a.constant || !b.constant || sizeA == INT64_MAX || sizeB == INT64_MAX)
      return true;
    return a.offset < b.offset + sizeB && b.offset < a.offset + sizeA;
  }

  void dropAliasing(std::vector<Entry> &memory, const Object &pointer,
                    int64_t size) {
    for (size_t i = 0; i < memory.size();)
      if (mayAlias(memory[i].pointer, pointer, memory[i].size, size))
        memory.erase(memory.begin() + static_cast<long>(i));
      else
        ++i;
  }

  void process(ir::Block *block, const Dominators &dom) {
    // What the pure instructions of the dominating blocks computed; the
    // entries of this block go when it is done.
    const size_t scope = undo_.size();
    // What memory holds here.  Loads are only reused within their block,
    // where the walk has seen every write in between.
    std::vector<Entry> memory;

    const std::vector<ir::Instruction *> snapshot(block->insts.begin(),
                                                  block->insts.end());
    for (ir::Instruction *inst : snapshot) {
      if (!inst->isLive())
        continue;
      bool next = false;
      switch (inst->op) {
      case ir::Opcode::Load: {
        Entry entry;
        entry.key = loadKey(inst->type, inst->operand(0));
        entry.pointer = resolveObject(inst->operand(0));
        entry.size = static_cast<int64_t>(ir::typeSize(inst->type));
        for (const Entry &other : memory)
          if (other.key == entry.key) {
            ir::replaceAllUsesWith(inst, other.value);
            module_.eraseInstruction(inst);
            next = true; // the same place was read or written before
            break;
          }
        if (!next) {
          entry.value = inst;
          memory.push_back(entry);
        }
        break;
      }
      case ir::Opcode::Store: {
        const Object pointer = resolveObject(inst->operand(1));
        const int64_t size =
            static_cast<int64_t>(ir::typeSize(inst->operand(0)->type));
        dropAliasing(memory, pointer, size);
        // The store stands for what a later load of the same place reads.
        Entry entry;
        entry.key = loadKey(inst->operand(0)->type, inst->operand(1));
        entry.value = inst->operand(0);
        entry.pointer = pointer;
        entry.size = size;
        memory.push_back(entry);
        break;
      }
      case ir::Opcode::Call: {
        if (inst->operand(0)->vkind != ir::ValueKind::Function) {
          memory.clear(); // an unknown callee can write anything
          break;
        }
        const auto *callee =
            static_cast<const ir::Function *>(inst->operand(0));
        if (callee->intrinsic() == ir::Intrinsic::MemSet ||
            callee->intrinsic() == ir::Intrinsic::MemCpy ||
            callee->intrinsic() == ir::Intrinsic::MemMove) {
          dropAliasing(memory, resolveObject(inst->operand(1)), INT64_MAX);
          break;
        }
        // A call can write anything the program can name.  The memory of a
        // local object that stays inside the function is not that.
        for (size_t i = 0; i < memory.size();) {
          const bool local =
              isAlloca(memory[i].pointer.base) &&
              noEscape_.count(
                  static_cast<const ir::Instruction *>(memory[i].pointer.base));
          if (local)
            ++i;
          else
            memory.erase(memory.begin() + static_cast<long>(i));
        }
        break;
      }
      default: {
        if (!valueNumberable(inst))
          break;
        const std::string key = keyOf(inst);
        const auto found = table_.find(key);
        if (found != table_.end()) {
          ir::replaceAllUsesWith(inst, found->second);
          module_.eraseInstruction(inst);
        } else {
          table_[key] = inst;
          undo_.push_back(key);
        }
        break;
      }
      }
      (void)next;
    }

    const auto children = dom.children.find(block);
    if (children != dom.children.end())
      for (ir::Block *child : children->second)
        process(child, dom);

    for (size_t i = undo_.size(); i > scope; --i)
      table_.erase(undo_[i - 1]);
    undo_.resize(scope);
  }

  ir::Module &module_;
  const std::set<const ir::Instruction *> &noEscape_;
  std::unordered_map<std::string, ir::Instruction *> table_;
  std::vector<std::string> undo_; // what this block added, to take back
};

// ---------------------------------------------------------------------------
// Dead code
// ---------------------------------------------------------------------------

// The stores of an alloca that nothing reads, and whose address no one
// else's memory can depend on, are for no one.
void removeDeadStores(ir::Function *fn, ir::Module &module) {
  for (ir::Block *block : fn->blocks) {
    const std::vector<ir::Instruction *> snapshot(block->insts.begin(),
                                                  block->insts.end());
    for (ir::Instruction *inst : snapshot) {
      if (inst->op != ir::Opcode::Alloca)
        continue;
      // Every use has to be a plain store through the alloca itself; a
      // getelementptr could be read through, and an address that is passed
      // anywhere is out of reach.
      std::vector<ir::Instruction *> stores;
      bool removable = true;
      for (const ir::Use &use : inst->uses) {
        if (!use.user->isLive())
          continue;
        if (use.user->op == ir::Opcode::Store && use.index == 1)
          stores.push_back(use.user);
        else {
          removable = false;
          break;
        }
      }
      if (!removable)
        continue;
      for (ir::Instruction *store : stores)
        module.eraseInstruction(store);
    }
  }
}

// Removes the instructions nothing can observe: a mark and sweep from the
// ones with an effect, which also takes care of phi cycles.
void removeDeadCode(ir::Function *fn, ir::Module &module) {
  std::set<ir::Instruction *> live;
  std::vector<ir::Instruction *> work;
  for (ir::Block *block : fn->blocks)
    for (ir::Instruction *inst : block->insts)
      if (inst->op == ir::Opcode::Store || inst->op == ir::Opcode::Call ||
          inst->isTerminator()) {
        live.insert(inst);
        work.push_back(inst);
      }
  while (!work.empty()) {
    ir::Instruction *inst = work.back();
    work.pop_back();
    for (ir::Value *operand : inst->operands) {
      if (operand->vkind != ir::ValueKind::Instruction)
        continue;
      ir::Instruction *def = static_cast<ir::Instruction *>(operand);
      if (!def->isLive() || live.count(def))
        continue;
      live.insert(def);
      work.push_back(def);
    }
  }
  for (ir::Block *block : fn->blocks) {
    const std::vector<ir::Instruction *> snapshot(block->insts.begin(),
                                                  block->insts.end());
    for (ir::Instruction *inst : snapshot)
      if (!live.count(inst))
        module.eraseInstruction(inst);
  }
}

// ---------------------------------------------------------------------------
// The pipeline
// ---------------------------------------------------------------------------

void optimizeFunction(ir::Function *fn, ir::Module &module) {
  if (fn->blocks.empty())
    return;
  simplifyCFG(fn, module);
  promoteMemToReg(fn, module);
  for (unsigned round = 0; round < 8; ++round) {
    const bool combined = combineInstructions(fn, module);
    const bool simplified = simplifyCFG(fn, module);
    if (!combined && !simplified)
      break;
  }
  Dominators dom;
  computeDominators(fn, dom);
  std::set<const ir::Instruction *> noEscape;
  findNoEscape(fn, noEscape);
  GVN(module, noEscape).run(fn, dom);
  removeDeadStores(fn, module);
  removeDeadCode(fn, module);
  simplifyCFG(fn, module);
}

// A private global that nothing refers to was read by code that is gone.
void removeUnusedGlobals(ir::Module &module) {
  for (size_t i = 0; i < module.globals.size();) {
    ir::GlobalVariable *global = module.globals[i];
    if (global->linkage == ir::Linkage::Private && !hasLiveUses(global))
      module.globals.erase(module.globals.begin() + static_cast<long>(i));
    else
      ++i;
  }
}

} // namespace

void optimizeModule(ir::Module &module) {
  for (ir::Function *fn : module.functions)
    if (!fn->isDeclaration)
      optimizeFunction(fn, module);
  removeUnusedGlobals(module);
}

} // namespace backend

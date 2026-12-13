#include "backend/RegAlloc.h"

#include <algorithm>
#include <climits>
#include <unordered_map>

#include "backend/ISel.h"

namespace backend {

namespace {

struct BitSet {
  std::vector<uint64_t> words;

  explicit BitSet(size_t bits) : words((bits + 63) / 64, 0) {}

  bool test(unsigned v) const { return (words[v >> 6] >> (v & 63)) & 1; }
  void set(unsigned v) { words[v >> 6] |= uint64_t(1) << (v & 63); }
  void reset(unsigned v) { words[v >> 6] &= ~(uint64_t(1) << (v & 63)); }

  // True when the bits that are set are not the same.
  bool differs(const BitSet &other) const {
    for (size_t i = 0; i < words.size(); ++i)
      if (words[i] != other.words[i])
        return true;
    return false;
  }

  template <typename F>
  void each(F f) const {
    for (size_t w = 0; w < words.size(); ++w)
      for (uint64_t bits = words[w]; bits; bits &= bits - 1)
        f(static_cast<unsigned>(w * 64 + __builtin_ctzll(bits)));
  }
};

// Calls `f` for every virtual register the instruction reads.
template <typename F>
void forEachUse(const MI &mi, F f) {
  for (const MO &use : mi.uses) {
    if (use.isVReg())
      f(use.reg);
    else if (use.isMem()) {
      if (use.base >= 8 && use.base != NoReg)
        f(use.base);
      if (use.index >= 8 && use.index != NoReg)
        f(use.index);
    }
  }
}

class Allocator {
public:
  Allocator(MFunction &fn, std::vector<VRegInfo> &info)
      : fn_(fn), info_(info) {}

  void run() {
    const size_t count = fn_.blocks.size();
    info_.assign(fn_.numVRegs, VRegInfo{});
    for (unsigned i = 0; i < 8 && i < info_.size(); ++i)
      info_[i].end = -2; // the hard registers are never allocated

    succs_.assign(count, {});
    for (size_t b = 0; b < count; ++b) {
      successors(fn_.blocks[b], succs_[b]);
      std::sort(succs_[b].begin(), succs_[b].end());
      succs_[b].erase(std::unique(succs_[b].begin(), succs_[b].end()),
                      succs_[b].end());
      // A block is not its own successor: what is live at its end does not
      // depend on the values live at its start.
      succs_[b].erase(std::remove(succs_[b].begin(), succs_[b].end(),
                                  static_cast<unsigned>(b)),
                      succs_[b].end());
    }

    computeLiveness(count);
    buildIntervals(count);
    buildClobbers();
    scan();
    finish(count);
  }

private:
  void computeLiveness(size_t count) {
    const size_t n = fn_.numVRegs;
    // Values read in the block before they are written there, and the ones
    // written there.
    std::vector<BitSet> used(count, BitSet(n)), defined(count, BitSet(n));
    for (size_t b = 0; b < count; ++b)
      for (const MI &mi : fn_.blocks[b].insts) {
        forEachUse(mi, [&](unsigned v) {
          if (!defined[b].test(v))
            used[b].set(v);
        });
        if (mi.def.isVReg())
          defined[b].set(mi.def.reg);
      }
    liveIn_.assign(count, BitSet(n));
    liveOut_.assign(count, BitSet(n));
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t b = count; b-- > 0;) {
        BitSet out(n);
        for (unsigned s : succs_[b])
          for (size_t w = 0; w < out.words.size(); ++w)
            out.words[w] |= liveIn_[s].words[w];
        changed = changed || liveOut_[b].differs(out);
        liveOut_[b] = out;
        BitSet in(n);
        for (size_t w = 0; w < in.words.size(); ++w)
          in.words[w] =
              used[b].words[w] | (out.words[w] & ~defined[b].words[w]);
        changed = changed || liveIn_[b].differs(in);
        liveIn_[b] = in;
      }
    }
  }

  void buildIntervals(size_t count) {
    for (size_t b = 0; b < count; ++b) {
      const MBlock &block = fn_.blocks[b];
      if (block.insts.empty())
        continue;
      // What the block writes: a result that is live after its definition
      // has to hold its register there.
      BitSet live = liveOut_[b];
      for (size_t i = block.insts.size(); i-- > 0;) {
        const MI &mi = block.insts[i];
        if (mi.def.isVReg()) {
          if (live.test(mi.def.reg)) {
            VRegInfo &v = info_[mi.def.reg];
            v.start = std::min(v.start, mi.pos);
            v.end = std::max(v.end, mi.pos);
          }
          live.reset(mi.def.reg);
        }
        forEachUse(mi, [&](unsigned v) {
          info_[v].end = std::max(info_[v].end, mi.pos);
          live.set(v);
        });
      }
      // A value that is live where a block begins is live over the whole
      // block, wherever in the order it was defined: a range can run
      // around a loop and back, and one interval has to cover every block
      // it runs through, or another value takes its register away inside
      // the loop.  The interval is the span of all those blocks, which is
      // more than the range; that only costs registers, never correctness.
      const int first = block.insts.front().pos;
      const int last = block.insts.back().pos;
      liveIn_[b].each([&](unsigned v) {
        VRegInfo &vi = info_[v];
        vi.start = std::min(vi.start, first);
        vi.end = std::max(vi.end, last);
      });
    }
  }

  void buildClobbers() {
    for (const MBlock &block : fn_.blocks)
      for (const MI &mi : block.insts) {
        for (unsigned r = 0; r < 8; ++r) {
          if (mi.lateClobber & regBit(r))
            late_[r].push_back(mi.pos);
          if (mi.earlyClobber & regBit(r))
            early_[r].emplace_back(mi.pos, &mi);
        }
        if (mi.def.isVReg())
          defAt_[mi.pos] = &mi;
      }
  }

  // The instruction that writes the register where its interval starts.
  const MI *defInstruction(int start, unsigned v) const {
    const auto it = defAt_.find(start);
    if (it == defAt_.end() || !it->second->def.isVReg() ||
        it->second->def.reg != v)
      return nullptr;
    return it->second;
  }

  // The operand positions at which an instruction reads a register.
  static uint32_t readAt(const MI &mi, unsigned v) {
    uint32_t mask = 0;
    for (unsigned i = 0; i < mi.uses.size(); ++i) {
      const MO &use = mi.uses[i];
      if ((use.isVReg() && use.reg == v) ||
          (use.isMem() && (use.base == v || use.index == v)))
        mask |= 1u << i;
    }
    return mask;
  }

  // The result takes the place of the dying operand: the instruction reads
  // the operand before it writes its result.
  static bool takesOver(const MI &def, unsigned dying) {
    return (def.coalesce & readAt(def, dying)) != 0;
  }

  // An instruction destroys the register within the interval.  A value that
  // is live where the instruction sits needs the register before and after
  // it, unless the instruction is what defines the value: divisions and
  // calls write their fixed registers after the clobber, so their results
  // may take one.
  bool clobbered(unsigned v, unsigned r) const {
    const VRegInfo &vi = info_[v];
    for (int p : late_[r])
      if (vi.start <= p && p < vi.end && !defInstruction(p, v))
        return true;
    for (const auto &event : early_[r]) {
      const int p = event.first;
      if (vi.start <= p && p <= vi.end && !defInstruction(p, v)) {
        // An operand that is read before the clobber may sit in the
        // register when it dies at the instruction.
        const MI &mi = *event.second;
        if (p == vi.end && (mi.readFirst & readAt(mi, v)))
          continue;
        return true;
      }
    }
    return false;
  }

  // Nothing but the active intervals keeps the register from the value.
  bool usable(unsigned v, unsigned r, const MI *def) const {
    if (clobbered(v, r))
      return false;
    return !def || !(def->defAvoid & regBit(r));
  }

  bool isFree(unsigned v, unsigned r, const MI *def) const {
    for (unsigned j : active_)
      if (info_[j].reg == r)
        return false;
    return usable(v, r, def);
  }

  void scan() {
    std::vector<unsigned> order;
    for (unsigned v = 8; v < fn_.numVRegs; ++v)
      if (info_[v].end >= 0)
        order.push_back(v);
    std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) {
      return info_[a].start != info_[b].start ? info_[a].start < info_[b].start
                                              : a < b;
    });

    for (const unsigned v : order) {
      VRegInfo &vi = info_[v];
      const MI *def = defInstruction(vi.start, v);

      // The intervals that end here are over, and so is one whose register
      // this instruction takes over.
      for (auto it = active_.begin(); it != active_.end();) {
        const VRegInfo &j = info_[*it];
        if (j.end < vi.start ||
            (j.end == vi.start && def && takesOver(*def, *it)))
          it = active_.erase(it);
        else
          ++it;
      }

      // The result is best off in the register the operation leaves it in,
      // then in that of the operand it replaces.
      Reg wanted[3] = {NoReg, NoReg, NoReg};
      unsigned count = 0;
      if (def) {
        if (def->defHint != NoReg)
          wanted[count++] = def->defHint;
        for (unsigned i = 0; i < def->uses.size() && count < 3; ++i)
          if ((def->coalesce >> i) & 1u) {
            const MO &use = def->uses[i];
            if (use.isVReg() && use.reg != v &&
                info_[use.reg].end == vi.start && info_[use.reg].reg != NoReg)
              wanted[count++] = info_[use.reg].reg;
          }
      }
      Reg chosen = NoReg;
      for (unsigned i = 0; i < count && chosen == NoReg; ++i)
        if (isFree(v, wanted[i], def))
          chosen = wanted[i];
      for (Reg r : AllocRegs)
        if (chosen == NoReg && isFree(v, r, def))
          chosen = r;

      if (chosen == NoReg) {
        // Nothing is free: of the intervals in the way, the one that ends
        // last gives up its register when this one ends before it, and
        // otherwise this one goes to a stack slot.
        unsigned victim = UINT_MAX;
        for (unsigned j : active_)
          if ((victim == UINT_MAX || info_[j].end > info_[victim].end) &&
              usable(v, info_[j].reg, def))
            victim = j;
        if (victim == UINT_MAX || info_[victim].end <= vi.end) {
          vi.reg = NoReg;
          continue;
        }
        chosen = info_[victim].reg;
        info_[victim].reg = NoReg;
        active_.erase(std::find(active_.begin(), active_.end(), victim));
      }
      vi.reg = chosen;
      active_.push_back(v);
    }
  }

  // The registers that hold something live.
  uint8_t maskOf(const BitSet &live) const {
    uint8_t mask = 0;
    live.each([&](unsigned v) {
      if (info_[v].reg != NoReg)
        mask = static_cast<uint8_t>(mask | regBit(info_[v].reg));
    });
    return mask;
  }

  void finish(size_t count) {
    // The slots lie below the allocas of the function.
    int below = 0;
    for (const FrameObject &object : fn_.frameObjects)
      below = std::min(below, object.offset);
    int spillBytes = 0;
    for (unsigned v = 8; v < fn_.numVRegs; ++v)
      if (info_[v].end >= 0 && info_[v].reg == NoReg) {
        spillBytes += 4;
        info_[v].slot = below - spillBytes;
      }
    fn_.spillBytes = spillBytes;

    // Which registers hold something live around each instruction: what
    // the expansion of an instruction may not use as scratch registers.
    for (size_t b = 0; b < count; ++b) {
      const MBlock &block = fn_.blocks[b];
      BitSet live = liveOut_[b];
      for (size_t i = block.insts.size(); i-- > 0;) {
        MI &mi = fn_.blocks[b].insts[i];
        mi.liveOut = maskOf(live);
        if (mi.def.isVReg())
          live.reset(mi.def.reg);
        forEachUse(mi, [&](unsigned v) { live.set(v); });
        mi.liveIn = maskOf(live);
      }
    }
  }

  MFunction &fn_;
  std::vector<VRegInfo> &info_;
  std::vector<std::vector<unsigned>> succs_;
  std::vector<BitSet> liveIn_, liveOut_;
  std::vector<int> late_[8];
  std::vector<std::pair<int, const MI *>> early_[8];
  std::unordered_map<int, const MI *> defAt_;
  std::vector<unsigned> active_;
};

} // namespace

bool allocateRegisters(MFunction &fn, std::vector<VRegInfo> &info) {
  Allocator(fn, info).run();
  return true;
}

} // namespace backend

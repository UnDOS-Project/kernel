#pragma once

#include <kernel/__core.hpp>
#include <kernel/kobject/KObjectT.hpp>
#include <kernel/tty/tty.hpp>

namespace kernel {

// TODO: Check these, I don't like a destructor
struct KVttySourceObject : KObjectT<KVttySourceObject, 1, TYPE_TTY_SOURCE> {
  using KObjectT::KObjectT;
  tty::VttyPtr vtty;

  ~KVttySourceObject() override {
    if (vtty) {
      vtty->close_source();
    }
  }
};

// TODO: Check these, I don't like a destructor
struct KVttySinkObject : KObjectT<KVttySinkObject, 1, TYPE_TTY_SINK> {
  using KObjectT::KObjectT;
  tty::VttyPtr vtty;

  ~KVttySinkObject() override {
    if (vtty) {
      vtty->close_sink();
    }
  }
};

DEFINE_KOBJECT_TRAITS(TYPE_TTY_SINK, KVttySinkObject);
DEFINE_KOBJECT_TRAITS(TYPE_TTY_SOURCE, KVttySourceObject);
}// namespace kernel

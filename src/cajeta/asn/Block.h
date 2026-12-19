// Block - the AST node for a brace-delimited list of statements.

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "BlockStatement.h"

#include "list"

using namespace std;

namespace cajeta {
    class Method;

    class BlockStatement;

    class Block : public AbstractSyntaxNode {
    public:
        Block(antlr4::Token* token) : AbstractSyntaxNode(token) { }

        Block() : AbstractSyntaxNode(nullptr) { }

        llvm::Value* generateCode(CajetaModulePtr module) override;

        /** The children's types; during a body pre-pass inside a scratch scope of the block's own, so its locals stay its own. */
        void resolveTypes(CajetaModulePtr module) override;
    };

    typedef shared_ptr<Block> BlockPtr;
}


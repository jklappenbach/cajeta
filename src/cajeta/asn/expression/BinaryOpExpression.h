//
// Created by James Klappenbach on 4/8/23.
//

#pragma once

#include "Expression.h"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>

namespace cajeta {

    // Trap when `condTrap` holds, after a line on stderr that names the operation `label` and
    // the operands' width.
    void emitUbTrap(CajetaModulePtr module,
                    llvm::IRBuilder<>& b,
                    llvm::Value* condTrap,
                    const std::string& label,
                    unsigned bits);
    // Emit a signed-overflow-trapping arithmetic op (defined in the .cpp): the trap
    // is `ud2` behind a `jo`, so every in-language `+`/`*` faults instead of wrapping.
    llvm::Value* emitSignedOverflowOp(CajetaModulePtr module,
                                       llvm::IRBuilder<>& b,
                                       llvm::Intrinsic::ID intrinId,
                                       llvm::Value* l,
                                       llvm::Value* r,
                                       const std::string& label);


    /** Binary operators in grammar order; the assignment forms are right-associative. */
    enum BinaryOp {
        BINARY_OP_ADD,
        BINARY_OP_SUB,
        BINARY_OP_MUL,
        BINARY_OP_DIV,
        BINARY_OP_BITAND,
        BINARY_OP_BITOR,
        BINARY_OP_BITXOR,
        BINARY_OP_SHIFTRIGHT,
        BINARY_OP_USHIFTRIGHT,
        BINARY_OP_SHIFTLEFT,
        BINARY_OP_MOD,
        BINARY_OP_ASSIGN,
        BINARY_OP_ADD_EQUALS,
        BINARY_OP_SUB_EQUALS,
        BINARY_OP_MUL_EQUALS,
        BINARY_OP_DIV_EQUALS,
        BINARY_OP_BITAND_EQUALS,
        BINARY_OP_BITOR_EQUALS,
        BINARY_OP_BITXOR_EQUALS,
        BINARY_OP_SHIFTRIGHT_EQUALS,
        BINARY_OP_USHIFTRIGHT_EQUALS,
        BINARY_OP_SHIFTLEFT_EQUALS,
        BINARY_OP_MOD_EQUALS,
        // Comparisons → i1
        BINARY_OP_LT,
        BINARY_OP_LE,
        BINARY_OP_GT,
        BINARY_OP_GE,
        BINARY_OP_EQ,
        BINARY_OP_NE,
        // Short-circuit logical → i1
        BINARY_OP_LOGAND,
        BINARY_OP_LOGOR
    };

    class BinaryOpExpression : public Expression {
    private:
        BinaryOp binaryOp;
        bool assignment;
        bool requireIntOps;
        MethodPtr overrideMethod;
        bool arenaEligible = false;
    public:
        BinaryOpExpression(BinaryOp binaryOp, antlr4::Token* token) : Expression(token) { exprKind = ExprKind::BinaryOp;
            overrideMethod = nullptr;
            this->binaryOp = binaryOp;

            switch (binaryOp) {
                case BINARY_OP_ADD:
                case BINARY_OP_SUB:
                case BINARY_OP_MUL:
                case BINARY_OP_DIV:
                    assignment = false;
                    break;
                case BINARY_OP_BITAND:
                case BINARY_OP_BITOR:
                case BINARY_OP_BITXOR:
                case BINARY_OP_SHIFTRIGHT:
                case BINARY_OP_USHIFTRIGHT:
                case BINARY_OP_SHIFTLEFT:
                case BINARY_OP_MOD:
                    assignment = false;
                    requireIntOps = true;
                    break;
                case BINARY_OP_ASSIGN:
                case BINARY_OP_ADD_EQUALS:
                case BINARY_OP_SUB_EQUALS:
                case BINARY_OP_MUL_EQUALS:
                case BINARY_OP_DIV_EQUALS:
                    assignment = true;
                    break;
                case BINARY_OP_BITAND_EQUALS:
                case BINARY_OP_BITOR_EQUALS:
                case BINARY_OP_BITXOR_EQUALS:
                case BINARY_OP_SHIFTRIGHT_EQUALS:
                case BINARY_OP_USHIFTRIGHT_EQUALS:
                case BINARY_OP_SHIFTLEFT_EQUALS:
                case BINARY_OP_MOD_EQUALS:
                    assignment = true;
                    requireIntOps = true;
                    break;
                case BINARY_OP_LT:
                case BINARY_OP_LE:
                case BINARY_OP_GT:
                case BINARY_OP_GE:
                case BINARY_OP_EQ:
                case BINARY_OP_NE:
                case BINARY_OP_LOGAND:
                case BINARY_OP_LOGOR:
                    assignment = false;
                    break;
            }
        }

        bool isAssignment() const { return assignment; }

        // Override-aware comparison result type: the override's declared return, `boolean`
        // when there is none, or nullptr while the operands are still unresolvable.
        CajetaTypePtr comparisonResultType(CajetaModulePtr module);
        BinaryOp getBinaryOp() const { return binaryOp; }

        // Set by Method's escape pre-pass for a String concat binding to a non-escaping
        // local: concat then bump-allocates from the frame arena and registers no drop.
        void setArenaEligible(bool b) { arenaEligible = b; }
        bool isArenaEligible() const { return arenaEligible; }

        void resolveTypes(CajetaModulePtr module) override {
            AbstractSyntaxNode::resolveTypes(module);
            // Comparisons and short-circuit logicals are boolean, NOT the LHS type: a
            // reference LHS typed as its own class missed every overload silently.
            switch (binaryOp) {
                case BINARY_OP_LT:
                case BINARY_OP_LE:
                case BINARY_OP_GT:
                case BINARY_OP_GE:
                case BINARY_OP_EQ:
                case BINARY_OP_NE: {
                    // A comparison override may return NON-boolean, and unresolvable operands
                    // leave the type UNSET: a premature boolean stamp breaks overload resolution.
                    resolvedType = comparisonResultType(module);
                    return;
                }
                case BINARY_OP_LOGAND:
                case BINARY_OP_LOGOR:
                    resolvedType = CajetaType::of("boolean");
                    return;
                default:
                    break;
            }
            if (!children.empty()) {
                if (auto lhs = dynamic_pointer_cast<Expression>(children[0])) {
                    resolvedType = lhs->getResolvedType();
                }
            }
        }

        llvm::Value* generateCode(CajetaModulePtr module) override;

    private:
        // `*` on a matrix LHS; sets resolvedType, or returns nullptr for an unhandled form.
        llvm::Value* generateMatrixMul(CajetaModulePtr module, llvm::Value* lhs,
                                       llvm::Value* rhs,
                                       const ExpressionPtr& lhsAst,
                                       const ExpressionPtr& rhsAst);
    };
} // code
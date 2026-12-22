#pragma once

#include <string>
#include <utility>
#include <variant>

namespace proscenia {

enum class ErrorCode {
    InvalidArgument,
    NotFound,
    IoError,
    FormatError,
    Unsupported,
    AbiMismatch,
    JitForbidden,
    ScriptError,
    InternalError,
};

struct Error {
    ErrorCode code = ErrorCode::InternalError;
    std::string message;
};

template <typename T>
class Result {
public:
    static Result ok(T value) { return Result(std::move(value)); }
    static Result fail(ErrorCode code, std::string message) {
        return Result(Error{code, std::move(message)});
    }

    [[nodiscard]] bool has_value() const noexcept { return std::holds_alternative<T>(storage_); }
    explicit operator bool() const noexcept { return has_value(); }

    [[nodiscard]] const T& value() const { return std::get<T>(storage_); }
    [[nodiscard]] T& value() { return std::get<T>(storage_); }
    [[nodiscard]] const Error& error() const { return std::get<Error>(storage_); }

private:
    explicit Result(T value) : storage_(std::move(value)) {}
    explicit Result(Error err) : storage_(std::move(err)) {}

    std::variant<T, Error> storage_;
};

template <>
class Result<void> {
public:
    static Result ok() { return Result(true, {}); }
    static Result fail(ErrorCode code, std::string message) {
        return Result(false, Error{code, std::move(message)});
    }

    [[nodiscard]] bool has_value() const noexcept { return ok_; }
    explicit operator bool() const noexcept { return ok_; }
    [[nodiscard]] const Error& error() const { return error_; }

private:
    Result(bool ok, Error err) : ok_(ok), error_(std::move(err)) {}

    bool ok_ = false;
    Error error_{};
};

} // namespace proscenia

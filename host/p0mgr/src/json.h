// 极简 JSON（只覆盖冻结协议子集）：对象/数组/字符串/数字/布尔/null。
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace p0 {

class Json {
public:
    enum class T { Null, Bool, Num, Str, Arr, Obj };

    Json() = default;
    static Json Null() { return Json(); }
    static Json Bool(bool v);
    static Json Num(double v);
    static Json Str(const std::string& v);
    static Json Arr();
    static Json Obj();

    T type() const { return t_; }
    bool isNull() const { return t_ == T::Null; }
    bool isObj() const { return t_ == T::Obj; }
    bool isArr() const { return t_ == T::Arr; }

    // 取成员（不存在返回 Null 静态对象）
    const Json& operator[](const std::string& k) const;
    // 安全取标量
    std::string asStr(const std::string& defv = "") const;
    double asNum(double defv = 0) const;
    int asInt(int defv = 0) const;
    bool asBool(bool defv = false) const;

    // 构造
    void set(const std::string& k, Json v);
    void push(Json v);
    const std::vector<Json>& arr() const { return arr_; }
    size_t size() const { return t_ == T::Arr ? arr_.size() : obj_.size(); }

    std::string dump() const;
    static bool parse(const std::string& in, Json& out);

private:
    T t_ = T::Null;
    bool b_ = false;
    double num_ = 0;
    std::string s_;
    std::vector<Json> arr_;
    std::vector<std::pair<std::string, Json>> obj_;  // 保序，便于日志

    static std::string esc(const std::string& s);
};

}  // namespace p0

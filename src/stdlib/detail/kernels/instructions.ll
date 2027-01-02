; Portable, precompiled expansions of external calls. The first operand is
; the actual declaration selected by the binder, for exceptional inputs.
source_filename = "stdlib/instructions.ll"

declare double @llvm.ceil.f64(double)
declare double @llvm.floor.f64(double)
declare double @llvm.trunc.f64(double)
declare double @llvm.round.f64(double)
declare double @llvm.roundeven.f64(double)
declare double @llvm.copysign.f64(double, double)
declare double @llvm.fma.f64(double, double, double)

define double @ceil(ptr %host, double %x) alwaysinline {
    %v = call double @llvm.ceil.f64(double %x)
    ret double %v
}

define double @floor(ptr %host, double %x) alwaysinline {
    %v = call double @llvm.floor.f64(double %x)
    ret double %v
}

define double @truncate(ptr %host, double %x) alwaysinline {
    %v = call double @llvm.trunc.f64(double %x)
    ret double %v
}

define double @nearest_away(ptr %host, double %x) alwaysinline {
    %v = call double @llvm.round.f64(double %x)
    ret double %v
}

define double @copy_sign(ptr %host, double %x, double %sign) alwaysinline {
    %v = call double @llvm.copysign.f64(double %x, double %sign)
    ret double %v
}

define double @multiply_add(ptr %host, double %x, double %y, double %z) alwaysinline {
    %v = call double @llvm.fma.f64(double %x, double %y, double %z)
    ret double %v
}

define double @next_toward(ptr %host, double %x, double %y) #0 {
    ; Both x and its neighbor must be normal. The target may be infinite.
    %a = bitcast double %x to i64
    %b = bitcast double %y to i64
    %mag = and i64 %a, u0x7fffffffffffffff
    %distance = sub i64 %mag, u0x0010000000000001
    %interior = icmp ult i64 %distance, u0x7fdffffffffffffe
    %target = and i64 %b, u0x7fffffffffffffff
    %ordered = icmp ule i64 %target, u0x7ff0000000000000
    %normal = and i1 %interior, %ordered
    br i1 %normal, label %fast, label %slow
fast:
    ; Opposite signs always move the magnitude toward zero.
    %difference = xor i64 %a, %b
    %same_sign = icmp sge i64 %difference, 0
    %larger = icmp ugt i64 %b, %a
    %advance = and i1 %same_sign, %larger
    %step = select i1 %advance, i64 1, i64 -1
    %next = add i64 %a, %step
    %equal = icmp eq i64 %a, %b
    %result = select i1 %equal, i64 %b, i64 %next
    %value = bitcast i64 %result to double
    ret double %value
slow:
    %other = call double %host(double %x, double %y)
    ret double %other
}

define double @remainder_trunc(ptr %host, double %x, double "jvav.constant" %divisor) #1 {
    %value = call double @binary_remainder(ptr %host, double %x, double %divisor, i1 false)
    ret double %value
}

define double @remainder_even(ptr %host, double %x, double "jvav.constant" %divisor) #1 {
    %value = call double @binary_remainder(ptr %host, double %x, double %divisor, i1 true)
    ret double %value
}

define internal double @binary_remainder(ptr %host, double %x, double %divisor, i1 %nearest) alwaysinline {
    ; Decode the constant as an unsigned power of two. For -969 <= k <= 970
    ; and 2^(k-1) <= |x| < 2^(k+52), both scalings are exact and any nonzero
    ; difference is normal. Keep non-finite inputs away from FP arithmetic.
    %bits = bitcast double %divisor to i64
    %magnitude = and i64 %bits, u0x7fffffffffffffff
    %fraction = and i64 %bits, u0x000fffffffffffff
    %power = icmp eq i64 %fraction, 0
    %exponent = lshr i64 %magnitude, 52
    %offset = sub i64 %exponent, 54
    %safe = icmp ult i64 %offset, 1940
    %supported = and i1 %power, %safe
    %input = bitcast double %x to i64
    %field = lshr i64 %input, 52
    %e = and i64 %field, 2047
    %start = sub i64 %exponent, 1
    %distance = sub i64 %e, %start
    %interior = icmp ult i64 %distance, 53
    %valid = and i1 %supported, %interior
    br i1 %valid, label %fast, label %slow
fast:
    %inverse = sub i64 2046, %exponent
    %encoding = shl i64 %inverse, 52
    %reciprocal = bitcast i64 %encoding to double
    %absolute = bitcast i64 %magnitude to double
    %ratio = fmul double %x, %reciprocal
    br i1 %nearest, label %even, label %trunc
even:
    %rounded = call double @llvm.roundeven.f64(double %ratio)
    br label %subtract
trunc:
    %integer = call double @llvm.trunc.f64(double %ratio)
    br label %subtract
subtract:
    %count = phi double [ %rounded, %even ], [ %integer, %trunc ]
    %multiple = fmul double %count, %absolute
    %remainder = fsub double %x, %multiple
    %signed = call double @llvm.copysign.f64(double %remainder, double %x)
    %nonzero = fcmp one double %remainder, 0.0
    %can_flip = and i1 %nearest, %nonzero
    %value = select i1 %can_flip, double %remainder, double %signed
    ret double %value
slow:
    %other = call double %host(double %x, double %divisor)
    ret double %other
}

attributes #0 = { alwaysinline "jvav.guarded" }
attributes #1 = { alwaysinline "jvav.guarded" "jvav.targets"="aarch64 arm64 x86_64:+sse4.1 i386:+sse4.1" }

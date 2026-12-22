using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;

namespace BenchCSharp;

struct Vec2
{
    public double X;
    public double Y;
    public Vec2(double x, double y) { X = x; Y = y; }
    public double Length() => Math.Sqrt(X * X + Y * Y);
}

interface IDamageable
{
    void TickDamage(double dmg);
    double GetHealth();
}

sealed class Enemy : IDamageable
{
    public double Hp;
    public double Armor;
    public Enemy(double hp, double armor) { Hp = hp; Armor = armor; }
    public void TickDamage(double dmg)
    {
        double reduced = dmg * (1.0 - Armor);
        Hp = Math.Clamp(Hp - reduced, 0.0, 100.0);
    }
    public double GetHealth() => Hp;
}

sealed class Packet
{
    public long Id;
    public long Payload;
    public Packet(long id, long payload) { Id = id; Payload = payload; }
}

static class Program
{
    static long Fib(long n) => n <= 1 ? n : Fib(n - 1) + Fib(n - 2);

    static Vec2 StepVec(Vec2 pos, Vec2 vel, double dt)
    {
        double nx = Math.Clamp(pos.X + vel.X * dt, -1000.0, 1000.0);
        double ny = Math.Clamp(pos.Y + vel.Y * dt, -1000.0, 1000.0);
        return new Vec2(pos.X + (nx - pos.X) * 0.5, pos.Y + (ny - pos.Y) * 0.5);
    }

    static long BenchMathStructs()
    {
        var p = new Vec2(1.0, 2.0);
        var v = new Vec2(3.5, -2.25);
        double total = 0.0;
        for (int i = 0; i < 200000; i++)
        {
            p = StepVec(p, v, 0.016);
            total += p.Length();
            if (p.X > 50.0) v = new Vec2(-v.X, v.Y);
            if (p.Y < -50.0) v = new Vec2(v.X, -v.Y);
        }
        return (long)Math.Floor(total / 1000.0);
    }

    static long? LookupBonus(Dictionary<string, long> scores, string key)
    {
        if (!scores.TryGetValue(key, out long v)) return null;
        if (v <= 10) return null;
        return v * 2;
    }

    static long BenchMapsDecides()
    {
        var scores = new Dictionary<string, long> { ["k0"] = 0 };
        var keys = new List<string>(200);
        for (int i = 0; i < 200; i++)
        {
            string k = $"k{i}";
            scores[k] = i;
            keys.Add(k);
        }
        long acc = 0;
        for (int round = 0; round < 100; round++)
        {
            foreach (var k in keys)
            {
                long? bonus = LookupBonus(scores, k);
                if (bonus.HasValue) acc += bonus.Value;
            }
        }
        return acc;
    }

    static double ApplyFrameTick(IDamageable target, double dmg)
    {
        target.TickDamage(dmg);
        return target.GetHealth();
    }

    static long BenchEntityTick()
    {
        var enemies = new List<Enemy>(2000);
        for (int i = 0; i < 2000; i++)
            enemies.Add(new Enemy(100.0, 0.25));

        double totalHp = 0.0;
        for (int frame = 0; frame < 20; frame++)
        {
            foreach (var e in enemies)
                totalHp += ApplyFrameTick(e, 1.5);
        }
        return (long)Math.Floor(totalHp / 1000.0);
    }

    static long ProcessBatch(long batchId)
    {
        var items = new List<Packet>(100);
        for (long i = 0; i < 100; i++)
            items.Add(new Packet(batchId * 100 + i, i * 3));
        long sum = 0;
        foreach (var item in items)
            sum += item.Payload;
        return sum;
    }

    static long BenchAllocList()
    {
        long total = 0;
        for (long b = 0; b < 500; b++)
            total += ProcessBatch(b);
        return total;
    }

    static (string label, double bestMs) RunTimed(string prefix, Func<long> fn)
    {
        // Warmup for .NET Tiered JIT
        long res = fn();
        res = fn();
        double bestMs = double.MaxValue;
        var sw = new Stopwatch();
        for (int r = 0; r < 5; r++)
        {
            sw.Restart();
            res = fn();
            sw.Stop();
            double dt = sw.Elapsed.TotalMilliseconds;
            if (dt < bestMs) bestMs = dt;
        }
        return ($"{prefix} = {res}", bestMs);
    }

    static int Main(string[] args)
    {
        if (args.Length != 1)
        {
            Console.Error.WriteLine("Usage: BenchCSharp <benchmark_id>");
            return 1;
        }
        var (label, bestMs) = args[0] switch
        {
            "01_fib" => RunTimed("fib(30)", () => Fib(30)),
            "02_math_structs" => RunTimed("math_structs", BenchMathStructs),
            "03_maps_decides" => RunTimed("maps_decides", BenchMapsDecides),
            "04_entity_tick" => RunTimed("entity_tick", BenchEntityTick),
            "05_alloc_list" => RunTimed("alloc_list", BenchAllocList),
            _ => throw new ArgumentException($"Unknown benchmark: {args[0]}")
        };

        Console.WriteLine($"RESULT: {label}");
        Console.WriteLine($"TIME_MS: {bestMs.ToString("F4", CultureInfo.InvariantCulture)}");
        return 0;
    }
}

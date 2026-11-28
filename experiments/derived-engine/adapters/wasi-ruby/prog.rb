require 'json'
require 'digest'
require 'set'
require 'strscan'

DATA, SIZE = ARGV[0], ARGV[1]
P = {
  's' => { rec: 15000, corp: 2_000_000, nodes: 15000, edges: 75_000, fib: 4000, fac: 1500, marsh: 20000 },
  'm' => { rec: 50000, corp: 6_000_000, nodes: 60000, edges: 300_000, fib: 15000, fac: 4000, marsh: 60000 },
}[SIZE]
$stdout.sync = true

def mark(n) = puts("@@FOLIO:#{n}")

class Lcg
  def initialize(s) = @s = s
  def next
    @s = (@s * 6364136223846793005 + 1442695040888963407) & 0xFFFFFFFFFFFFFFFF
    @s >> 33
  end
end

def h(s) = Digest::SHA256.hexdigest(s)[0, 16]

def doc(n)
  r = Lcg.new(7)
  words = %w[alpha beta gamma delta omega sigma kappa theta]
  recs = Array.new(n) do |i|
    {
      'id' => i,
      'name' => "#{words[r.next % 8]}-#{r.next % 1000}",
      'score' => (r.next % 100000) / 100.0,
      'tags' => Array.new(r.next % 5) { words[r.next % 8] },
      'nested' => { 'a' => r.next % 50, 'b' => Array.new(4) { r.next % 9 }, 'ok' => r.next.odd? },
      'note' => (r.next % 7).zero? ? nil : 'n' * (r.next % 20),
    }
  end
  { 'records' => recs, 'count' => n }
end

def t_json
  d = doc(P[:rec])
  s = JSON.generate(d)
  d2 = JSON.parse(s)
  raise 'json mismatch' unless d2 == d
  s2 = JSON.pretty_generate(d2)
  puts "json #{s.bytesize} #{h(s)} #{s2.bytesize} #{h(s2)}"
end

def corpus = File.binread(File.join(DATA, 'corpus.txt'), P[:corp]).force_encoding('ISO-8859-1')

def t_regex
  text = corpus
  words = text.scan(/[A-Za-z_][A-Za-z0-9_]{2,}/)
  cnt = Hash.new(0)
  words.each { |w| cnt[w] += 1 }
  top = cnt.sort_by { |k, v| [-v, k] }.first(3)
  defs = text.scan(/^\s*(?:def|class)\s+([A-Za-z_]\w*)/)
  nums = text.scan(/\b\d+\.\d+\b/)
  strs = text.scan(/'([^'\\\n]{0,40})'/)
  sub = text.gsub(/\s+/, ' ')
  ss = StringScanner.new(text[0, 400_000])
  toks = 0
  toks += 1 while ss.scan_until(/[A-Za-z]+/)
  puts "regex #{words.size} #{cnt.size} #{top.inspect} #{defs.size} #{h(defs.flatten.uniq.sort.join('|'))} #{nums.size} #{strs.size} #{sub.bytesize} #{h(sub)} #{toks}"
end

def t_graph
  n, m = P[:nodes], P[:edges]
  r = Lcg.new(5)
  adj = Array.new(n) { [] }
  m.times do
    a, b, w = r.next % n, r.next % n, 1 + r.next % 100
    adj[a] << [b, w]
    adj[b] << [a, w]
  end
  dist = { 0 => 0 }
  heap = [[0, 0]]
  push = lambda do |x|
    heap << x
    i = heap.size - 1
    while i > 0
      p = (i - 1) / 2
      break if (heap[p] <=> heap[i]) <= 0
      heap[p], heap[i] = heap[i], heap[p]
      i = p
    end
  end
  pop = lambda do
    top = heap[0]
    last = heap.pop
    unless heap.empty?
      heap[0] = last
      i = 0
      while true
        l, rr = 2 * i + 1, 2 * i + 2
        s = i
        s = l if l < heap.size && (heap[l] <=> heap[s]) < 0
        s = rr if rr < heap.size && (heap[rr] <=> heap[s]) < 0
        break if s == i
        heap[s], heap[i] = heap[i], heap[s]
        i = s
      end
    end
    top
  end
  done = Set.new
  until heap.empty?
    d, u = pop.call
    next if done.include?(u)
    done << u
    adj[u].each do |v, w|
      nd = d + w
      if nd < (dist[v] || (1 << 60))
        dist[v] = nd
        push.call([nd, v])
      end
    end
  end
  far = dist.sort_by { |k, v| [-v, -k] }.first(3)
  puts "graph #{dist.size} #{dist.values.sum} #{far.inspect}"
end

def t_big
  a, b = 0, 1
  P[:fib].times { a, b = b, a + b }
  f = (1..P[:fac]).inject(:*)
  puts "big #{a.to_s.size} #{h(a.to_s)} #{f.to_s.size} #{h(f.to_s)} #{(a % 1_000_000_007)}"
end

def t_marshal
  r = Lcg.new(3)
  data = Array.new(P[:marsh]) { |i| { i: i, s: "k#{r.next % 5000}", f: (r.next % 1000) / 8.0, a: [r.next % 10, r.next % 10] } }
  blob = Marshal.dump(data)
  back = Marshal.load(blob)
  raise 'marshal mismatch' unless back == data
  grouped = data.group_by { |x| x[:s] }
  puts "marshal #{grouped.size} #{data.sum { |x| x[:f] }}"
end

mark('init')
t_json
mark('json')
t_regex
mark('regex')
t_graph
mark('graph')
t_big
mark('big')
t_marshal
mark('done')

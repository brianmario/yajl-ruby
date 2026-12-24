# Run with ruby -Ilib benchmark/utf8.rb [megabytes per case].
require 'stringio'
require 'yajl'

megabytes = Integer(ARGV.fetch(0, 16))
samples = {
  'ascii'    => 'The quick brown fox jumps over the lazy dog. ',
  'japanese' => '東京から京都まで新幹線で旅行しました。',
  'chinese'  => '快速的棕色狐狸跳过了懒狗。',
  'emoji'    => '🌍🚀🌊🍀🎈🌻🐈',
  'mixed'    => 'One café in 東京, 你好! 🎉 ',
  'sparse'   => 'a' * 127 + 'é'
}
puts "sample\tinput\tbytes\tMiB/s"
samples.each do |name, sample|
  # Keep each string within one default IO read buffer.
  text = sample * (6144 / sample.bytesize)
  document = %("#{text}")
  iterations = megabytes * 1024 * 1024 / document.bytesize
  ['string', 'io'].each do |kind|
    parse = if kind == 'io'
              io = StringIO.new(document)
              -> { io.rewind; Yajl::Parser.parse(io) }
            else
              -> { Yajl::Parser.parse(document) }
            end
    raise "bad result for #{name}" unless parse.call == text
    50.times { parse.call }
    GC.start
    start = Process.clock_gettime(Process::CLOCK_MONOTONIC)
    iterations.times { parse.call }
    elapsed = Process.clock_gettime(Process::CLOCK_MONOTONIC) - start
    puts "%s\t%s\t%d\t%.1f" % [name, kind, document.bytesize, document.bytesize * iterations / elapsed / 1024**2]
  end
end

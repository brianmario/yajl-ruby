require File.expand_path(File.dirname(__FILE__) + '/spec_helper.rb')
require 'open3'
require 'rbconfig'

# What 1.5 does the way 1.4.5 did, although the code behind it is new. Some of it is odd, but programs
# written for 1.4 can depend on it, so it stays until 2.0. Every example here passes on 1.4.5 too.
describe "Compatibility with 1.4" do
  # Runs a script in its own process, for changes to classes that can't be undone. Returns its output.
  def run_script(script)
    lib = $LOAD_PATH.find { |dir| File.exist?(File.join(dir, 'yajl.rb')) }
    out, status = Open3.capture2e(RbConfig.ruby, '-W0', '-I', lib, '-ryajl', '-rstringio', '-', :stdin_data => script)
    expect([status.success?, out]).to match([true, anything])
    out
  end

  multiple = /Found multiple JSON objects in the stream but no block or the on_parse_complete callback/

  # Gives the reader one chunk at a time, whatever size it asks for.
  chunked_io = Class.new do
    def initialize(*chunks)
      @chunks = chunks
    end

    def read(_size, buffer)
      chunk = @chunks.shift
      chunk && buffer.replace(chunk)
    end
  end

  sources = {
    "Yajl::Parser.parse" => proc { |json| Yajl::Parser.parse(json) },
    "Yajl::Parser#parse" => proc { |json| Yajl::Parser.new.parse(json) },
    "Yajl.load"          => proc { |json| Yajl.load(json) },
    "an IO"              => proc { |json| Yajl::Parser.parse(StringIO.new(json)) },
    "an IO read bytewise" => proc { |json| Yajl::Parser.parse(StringIO.new(json), {}, 1) }
  }

  context "with neither a block nor on_parse_complete" do
    sources.each do |name, parse|
      it "should not count numbers as extra values, from #{name}" do
        expect(parse.call('1 2')).to eq(1)
        expect(parse.call('1 2 ')).to eq(1)
        expect(parse.call('1.0 2.0 3.0')).to eq(1.0)
        expect(parse.call('"s" 1')).to eq("s")
        expect(parse.call('null 1')).to be_nil
        expect(parse.call('1 null')).to eq(1)
        expect(parse.call('1 {"a":1}')).to eq(1)
      end

      it "should add what follows an array or hash to it, from #{name}" do
        expect(parse.call('[0] 1')).to eq([0, 1])
        expect(parse.call('{"a":1} "s" 5')).to eq("a" => 1, "s" => 5)
      end

      it "should return the last of a hash and a single value, from #{name}" do
        expect(parse.call('{"a":1} 2')).to eq(2)
        expect(parse.call('{"a":1} "s"')).to eq("s")
        expect(parse.call('{"a":1} null')).to be_nil
      end

      it "should raise for any other second value, from #{name}" do
        ['{"a":1} {"b":2}', '[1] [2]', '"a" "b"', 'null null', '[1] {"a":1}'].each do |json|
          expect { parse.call(json) }.to raise_error(Yajl::ParseError, multiple)
        end
      end

      it "should return the innermost open container of truncated input, or its pending key, from #{name}" do
        expect(parse.call('[1,2,')).to eq([1, 2])
        expect(parse.call('[[1],[2')).to eq([2])
        expect(parse.call('{"a":[1,')).to eq([1])
        expect(parse.call('{"a":{"b":1')).to eq("b" => 1)
        expect(parse.call('{"a":{"b":')).to eq("b")
      end
    end

    it "should return each element of an array given to #parse a piece at a time" do
      parser = Yajl::Parser.new
      pieces = ['[', '{"id":1},', '{"id":2},', '3,', '4]']
      expect(pieces.map { |piece| parser.parse(piece) }).to eq([[], {"id" => 1}, {"id" => 2}, 3, 4])

      parser = Yajl::Parser.new
      pieces = ['[1,', '[2],', '{"a":{"b":3}},', 'null]']
      expect(pieces.map { |piece| parser.parse(piece) }).to eq([[1], [2], {"a" => {"b" => 3}}, nil])
    end

    it "should let one parser parse several numbers but only one other value" do
      parser = Yajl::Parser.new
      expect(["1", "2", '{"a":1}', "3"].map { |json| parser.parse(json) }).to eq([1, 2, {"a" => 1}, 3])
      expect { parser.parse('{"b":1}') }.to raise_error(Yajl::ParseError, multiple)
    end

    it "should not return a frozen string for a key that ends up outside a hash" do
      expect(Yajl::Parser.parse('{"a":')).not_to be_frozen

      parser = Yajl::Parser.new
      expect(parser.parse('[{')).to eq({})
      array = parser.parse('"a":2}')
      expect(array).to eq([{}, "a", 2])
      expect(array[1]).not_to be_frozen
    end

    it "should treat the next string as a key after raising for a second hash" do
      parser = Yajl::Parser.new
      parser.parse('[1]')
      expect { parser.parse('{}') }.to raise_error(Yajl::ParseError, multiple)
      expect(parser.parse(' ')).to eq({})
      expect { parser.parse('"a"') }.to raise_error(Yajl::ParseError, multiple)
    end

    it "should ask for a callback before checking what it was given with <<" do
      [1, :a, "[1]"].each do |chunk|
        expect { Yajl::Parser.new << chunk }.to raise_error(Yajl::ParseError, /on_parse_complete callback isn't setup/)
      end
    end
  end

  context "when Encoding.default_internal changes during a parse" do
    around do |example|
      internal, verbose, $VERBOSE = Encoding.default_internal, $VERBOSE, nil
      begin
        Encoding.default_internal = nil
        example.run
      ensure
        Encoding.default_internal = internal
        $VERBOSE = verbose
      end
    end

    it "should use the new one for the values after a callback" do
      strings = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = lambda do |value|
        strings.concat(value.to_a.flatten)
        Encoding.default_internal = Encoding::UTF_16LE
      end
      parser << '{"a":"b"}{"c":"d"}["e"]'
      expect(strings.map(&:encoding)).to eq([Encoding::UTF_8] * 2 + [Encoding::UTF_16LE] * 3)
    end

    it "should use the new one for the values after a read" do
      chunks = ['["a",', '"b"]']
      io = Object.new
      io.define_singleton_method(:read) do |_size, buffer|
        Encoding.default_internal = Encoding::UTF_16LE if chunks.size == 1
        (chunk = chunks.shift) && buffer.replace(chunk)
      end
      expect(Yajl::Parser.new.parse(io).map(&:encoding)).to eq([Encoding::UTF_8, Encoding::UTF_16LE])
    end
  end

  context "after a callback raises" do
    # Gives a new parser each piece, with a callback that raises for its second value. Returns the
    # values, with the class of any error in the place where it was raised.
    def parse_raising(*pieces)
      events = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = lambda do |value|
        events << value
        raise "second" if events.size == 2
      end
      pieces.each do |piece|
        begin
          parser << piece
        rescue => e
          events << e.class
        end
      end
      events
    end

    it "should carry on with the next piece when the value wasn't an array or hash" do
      expect(parse_raising('"a"', 'null [9]', '[1]', '{"b":2}')).to eq(["a", nil, RuntimeError, [1], {"b" => 2}])
    end

    it "should still be inside an array or hash" do
      expect(parse_raising('[0]', '[1]', '[2]')).to eq([[0], [1], RuntimeError, Yajl::ParseError])
      expect(parse_raising('[0]', '{"a":1}', '{"b":2}')).to eq([[0], {"a" => 1}, RuntimeError, Yajl::ParseError])
      expect(parse_raising('[0]', '{}', '"b"', '[1]')).to eq([[0], {}, RuntimeError, "b", Yajl::ParseError])
    end

    it "should pass on a string that follows inside it, but not a number" do
      expect(parse_raising('[0]', '[1]', ',"b",2]')).to eq([[0], [1], RuntimeError, "b"])
      expect(parse_raising('[0]', '{"a":1}', ',"b":2}')).to eq([[0], {"a" => 1}, RuntimeError, "b"])
      expect(parse_raising('[0]', '[1]', ']', '[2]')).to eq([[0], [1], RuntimeError])
    end
  end

  context "reading from an IO" do
    it "should keep reading after an empty string" do
      expect(Yajl::Parser.parse(chunked_io.new('', '{"a":', '', '', '[1,2]', '', '}'))).to eq("a" => [1, 2])

      results = []
      Yajl::Parser.parse(chunked_io.new('[1]', '', '[2]', '')) { |value| results << value }
      expect(results).to eq([[1], [2]])
    end

    it "should pass the IO a buffer and the size it was given" do
      calls = []
      io = Object.new
      io.define_singleton_method(:read) do |size, buffer|
        calls << [size, buffer.class]
        calls.size == 1 ? buffer.replace("[1]") : nil
      end
      expect(Yajl::Parser.parse(io, {}, 5)).to eq([1])
      expect(calls).to eq([[5, String], [5, String]])
    end
  end

  context "when a program replaces methods" do
    parser_script = <<-'RUBY'
      log = []
      %s
      results = [
        Yajl::Parser.parse('[1]'), Yajl::Parser.parse('[1]', :symbolize_keys => true), Yajl.load('[1]'),
        Yajl::Parser.parse(StringIO.new('[1]')), Yajl::Parser.parse('[1]') { }
      ]
      print log.uniq.inspect, log.size, results.inspect
    RUBY

    {
      "Parser.new" => 'k = Yajl::Parser.singleton_class; k.send(:alias_method, :old, :new)
        k.send(:define_method, :new) { |options| log << options.class; old(options) }',
      "Parser#initialize" => 'Yajl::Parser.send(:define_method, :initialize) { |*args| log << Hash }',
      "Parser#parse" => 'k = Yajl::Parser; k.send(:alias_method, :old, :parse)
        k.send(:define_method, :parse) { |json, size, &block| log << Hash; old(json, size, &block) }',
      "Parser#parse, after defining its own method_added" => 'k = Yajl::Parser
        def k.method_added(name); end
        k.send(:alias_method, :old, :parse)
        k.send(:define_method, :parse) { |json, size, &block| log << Hash; old(json, size, &block) }',
      "Parser#parse, by prepending" => 'm = Module.new { define_method(:parse) { |json, size, &block| log << Hash; super(json, size, &block) } }
        Yajl::Parser.send(:prepend, m)',
      "Parser.new, by prepending" => 'm = Module.new { define_method(:new) { |options| log << options.class; super(options) } }
        Yajl::Parser.singleton_class.send(:prepend, m)'
    }.each do |name, patch|
      it "should call a replaced Yajl::#{name} from the class method" do
        expect(run_script(parser_script % patch)).to eq("[Hash]5[[1], [1], [1], [1], nil]")
      end
    end

    encoder_script = <<-'RUBY'
      log = []
      %s
      results = [
        Yajl::Encoder.encode([1]), Yajl::Encoder.encode([1], :pretty => true, :indent => ''), Yajl.dump([1]),
        Yajl::Encoder.encode([1], StringIO.new), Yajl::Encoder.encode([1]) { }
      ]
      print log.uniq.inspect, log.size, results.inspect
    RUBY

    {
      "Encoder.new" => 'k = Yajl::Encoder.singleton_class; k.send(:alias_method, :old, :new)
        k.send(:define_method, :new) { |options| log << options.class; old(options) }',
      "Encoder#initialize" => 'Yajl::Encoder.send(:define_method, :initialize) { |*args| log << Hash }',
      "Encoder#encode" => 'k = Yajl::Encoder; k.send(:alias_method, :old, :encode)
        k.send(:define_method, :encode) { |obj, io, &block| log << Hash; old(obj, io, &block) }',
      "Encoder#encode, by prepending" => 'm = Module.new { define_method(:encode) { |obj, io, &block| log << Hash; super(obj, io, &block) } }
        Yajl::Encoder.send(:prepend, m)'
    }.each do |name, patch|
      it "should call a replaced Yajl::#{name} from the class method" do
        expect(run_script(encoder_script % patch)).to eq(%q([Hash]5["[1]", "[\n1\n]", "[1]", nil, nil]))
      end
    end

    it "should call a replaced Yajl::Encoder#initialize from the JSON gem API's #to_json" do
      script = <<-'RUBY'
        require 'yajl/json_gem'
        calls = 0
        %s
        print [1].to_json, calls
      RUBY
      reopened = 'Yajl::Encoder.send(:define_method, :initialize) { calls += 1 }'
      prepended = 'Yajl::Encoder.send(:prepend, Module.new { define_method(:initialize) { calls += 1 } })'
      expect([run_script(script % reopened), run_script(script % prepended)]).to eq(["[1]1", "[1]1"])
    end

    it "should raise NoMethodError from the class method once what it calls is gone" do
      results = ["Parser.send(:undef_method, :parse)", "Parser.send(:remove_method, :parse)",
        "Parser.singleton_class.send(:undef_method, :new)", "Encoder.send(:undef_method, :encode)",
        "Encoder.send(:remove_method, :encode)", "Encoder.singleton_class.send(:undef_method, :new)"].map do |change|
        run_script("Yajl::#{change}; begin; #{change[/Parser/] ? "Yajl::Parser.parse('[1]')" : "Yajl::Encoder.encode([1])"}; rescue NoMethodError; print 'raised'; end")
      end
      expect(results).to eq(["raised"] * 6)
    end

    it "should call a replaced .new once a program has removed singleton_method_added" do
      out = run_script('
        class << Yajl::Parser
          remove_method(:singleton_method_added) rescue nil # 1.4 has none
          def new(*); print "replaced"; exit; end
        end
        Yajl::Parser.parse("[1]")')
      expect(out).to eq("replaced")
    end

    it "should not call a private #parse or #encode from the class method" do
      parser = Class.new(Yajl::Parser) { private :parse }
      encoder = Class.new(Yajl::Encoder) { private :encode }
      expect { parser.parse("[1]") }.to raise_error(NoMethodError)
      expect { parser.parse("[1]") { |value| value } }.to raise_error(NoMethodError)
      expect { encoder.encode([1]) }.to raise_error(NoMethodError)
      expect { encoder.encode([1]) { |chunk| chunk } }.to raise_error(NoMethodError)
    end

    it "should call a replaced Float#to_s" do
      script = <<-'RUBY'
        class Float
          alias old to_s
          def to_s; old + "0"; end
        end
        print Yajl::Encoder.encode([1.5, {2.5 => 3.5}]), Yajl.dump(4.5), Yajl::Encoder.new(:pretty => true).encode(5.5)
      RUBY
      expect(run_script(script)).to eq('[1.50,{"2.50":3.50}]4.505.50')
    end
  end

  context "passing arguments on" do
    it "should give Yajl.load's to Yajl::Parser.parse" do
      expect(Yajl::Parser).to receive(:parse).with('[1]', {}, nil).ordered
      Yajl.load('[1]')
      expect(Yajl::Parser).to receive(:parse).with('[1]', {:symbolize_keys => true}, 9).ordered
      Yajl.load('[1]', {:symbolize_keys => true}, 9)
    end

    it "should give Yajl.dump's to Yajl::Encoder.encode as one array" do
      expect(Yajl::Encoder).to receive(:encode).with([1], []).ordered
      Yajl.dump([1])
      expect(Yajl::Encoder).to receive(:encode).with([1], [{:pretty => true}]).ordered
      Yajl.dump([1], :pretty => true)
    end
  end

  context "encoding" do
    it "should look for :terminator with has_key?" do
      # As ActiveSupport's HashWithIndifferentAccess does.
      options = Class.new(Hash) do
        def has_key?(key)
          super(key.to_s)
        end

        def [](key)
          super(key.to_s)
        end
      end.new
      options['terminator'] = nil

      outputs = [
        lambda { |chunks| Yajl::Encoder.encode([1], options) { |chunk| chunks << chunk } },
        lambda { |chunks| Yajl::Encoder.new(options).encode([1]) { |chunk| chunks << chunk } }
      ].map { |encode| [].tap { |chunks| encode.call(chunks) } }
      expect(outputs).to eq([['[1]', nil], ['[1]', nil]])
    end

    it "should encode 255 levels of arrays and hashes, and refuse 256" do
      [lambda { |inner| [inner] }, lambda { |inner| {"k" => inner} }].each do |wrap|
        deepest = 255.times.inject(1) { |inner, _| wrap.call(inner) }

        [{}, {:pretty => true}].each do |options|
          expect(Yajl::Encoder.encode(deepest, options).count("[{")).to eq(255)
          expect {
            Yajl::Encoder.encode(wrap.call(deepest), options)
          }.to raise_error(Yajl::EncodeError, "Max nesting depth of 256 exceeded")
        end
      end

      # The limit still counts after something else that went as deep
      hashes = 254.times.inject(1) { |inner, _| {"k" => inner} }
      arrays = 254.times.inject(1) { |inner, _| [inner] }
      expect(Yajl::Encoder.encode([hashes, arrays]).count("[{")).to eq(509)
      expect {
        Yajl::Encoder.encode([hashes, [arrays]])
      }.to raise_error(Yajl::EncodeError, "Max nesting depth of 256 exceeded")
    end

    it "should encode objects nested 100 deep whose to_json calls the encoder, inside a Fiber" do
      node = Struct.new(:child) do
        def to_json(*)
          Yajl::Encoder.encode("child" => child)
        end
      end
      nested = 100.times.inject(nil) { |child, _| node.new(child) }

      expect(Fiber.new { Yajl::Encoder.encode(nested) }.resume).to eq('{"child":' * 100 + 'null' + '}' * 100)
    end

    it "should raise SystemStackError for objects that contain themselves" do
      hash = {}
      hash["self"] = Struct.new(:hash) { def to_json(*); Yajl::Encoder.encode(hash); end }.new(hash)

      expect { Yajl::Encoder.encode(hash) }.to raise_error(SystemStackError)
      expect { Fiber.new { Yajl::Encoder.encode(hash) }.resume }.to raise_error(SystemStackError)
      expect(Yajl::Encoder.encode([1])).to eq('[1]')
    end

    it "should use an on_progress callback replaced while encoding" do
      encoder = Yajl::Encoder.new
      first, second = [], []
      encoder.on_progress = lambda do |chunk|
        first << chunk
        encoder.on_progress = lambda { |later| second << later }
      end
      strings = Array.new(3) { "x" * 20_000 }
      rest = encoder.encode(strings)

      expect(first.size).to eq(1)
      expect(second).not_to be_empty
      expect(Yajl::Parser.parse((first + second).join + rest)).to eq(strings)
    end

    it "should use an on_progress callback that's first set while encoding" do
      [
        ->(setter, long) { [setter, long, 2] },
        ->(setter, long) { [1, [setter], 1.5, long, nil, {"a" => long}] },
        ->(setter, long) { {"a" => setter, "b" => long, :c => 2} },
        ->(setter, long) { {"a" => {"b" => setter}, "c" => [long, long], 4 => nil} }
      ].each do |build|
        encoder = Yajl::Encoder.new
        chunks = []
        setter = Object.new
        setter.define_singleton_method(:to_json) do |*|
          encoder.on_progress = lambda { |chunk| chunks << chunk }
          '"set"'
        end
        long = "x" * 10_000
        rest = encoder.encode(build.call(setter, long))

        expect(chunks).not_to be_empty
        expect(chunks.join + rest).to eq(Yajl::Encoder.encode(build.call("set", long)))
      end
    end

    it "should turn a hash key into a String before passing on a chunk" do
      calls = []
      key = Object.new
      key.define_singleton_method(:to_s) { calls << :to_s; "b" }
      Yajl::Encoder.encode({"a" => "x" * 10_000, key => 1}) { calls << :chunk }

      expect(calls.first(2)).to eq([:to_s, :chunk])
    end

    it "should call #to_s on what a hash key's #to_s returns" do
      name = Object.new
      name.define_singleton_method(:to_s) { "ok" }
      # The JSON gem specs add Object#to_json, which would be called instead.
      name.singleton_class.send(:undef_method, :to_json) if name.respond_to?(:to_json)
      key = Object.new
      key.define_singleton_method(:to_s) { name }

      expect(Yajl::Encoder.encode({key => 1})).to eq('{"ok":1}')
      expect(Yajl::Encoder.encode({key => 1}, :pretty => true)).to eq("{\n  \"ok\": 1\n}")

      name.define_singleton_method(:to_json) { |*| '"ok"' }
      expect { Yajl::Encoder.encode({key => 1}) }.to raise_error(Yajl::EncodeError, /non-string object as key/)
    end

    it "should go on with the same indent when the String it was given changes" do
      ["   ", " " * 700].each do |spaces|
        [:<<, :replace].each do |change|
          indent = spaces.dup
          changer = Object.new
          changer.define_singleton_method(:to_json) { |*| indent.send(change, "x" * 100_000); "1" }
          json = "[\n#{spaces}1,\n#{spaces}2\n]"

          expect(Yajl::Encoder.encode([changer, 2], :pretty => true, :indent => indent)).to eq(json)
        end
      end
    end

    it "should go on with the same indent when reading the other options changes it" do
      indent = "  ".dup
      options = Hash.new { |_, name| indent.replace("xx") if name == :html_safe; nil }
      options[:pretty] = true
      options[:indent] = indent

      expect(Yajl::Encoder.encode([1], options)).to eq("[\n  1\n]")
    end

    it "should escape a 0xE2 byte with :entities when it doesn't start a character" do
      expect(Yajl::Encoder.encode("\xE2".b, :entities => true)).to eq('"\u00E2"')
      expect(Yajl::Encoder.encode("a\xE2\x80", :entities => true).b).to eq("\"a\\u00E2\x80\"".b)
    end
  end
end

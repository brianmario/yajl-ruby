# encoding: UTF-8
require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
require 'tempfile'
require 'timeout'

describe "One-off JSON examples" do
  it "should not blow up with a bad surrogate trailer" do
    # https://github.com/brianmario/yajl-ruby/issues/176
    bad_json = "{\"e\":{\"\\uD800\\\\DC00\":\"a\"}}"

    Yajl::Parser.new.parse(bad_json)
  end

  it "should parse 23456789012E666 and return Infinity" do
    infinity = (1.0/0)
    silence_warnings do
      expect(Yajl::Parser.parse(StringIO.new('{"key": 23456789012E666}'))).to eq({"key" => infinity})
    end
  end

  it "should not parse JSON with a comment, with :allow_comments set to false" do
    json = StringIO.new('{"key": /* this is a comment */ "value"}')
    expect {
      Yajl::Parser.parse(json, :allow_comments => false)
    }.to raise_error(Yajl::ParseError)
  end

  it "should parse JSON with a comment, with :allow_comments set to true" do
    json = StringIO.new('{"key": /* this is a comment */ "value"}')
    expect {
      Yajl::Parser.parse(json, :allow_comments => true)
    }.not_to raise_error
  end

  it "should not parse invalid UTF8 with :check_utf8 set to true" do
    parser = Yajl::Parser.new(:check_utf8 => true)
    expect {
      parser.parse("[\"#{"\201\203"}\"]")
    }.to raise_error(Yajl::ParseError)
  end

  it "should parse invalid UTF8 with :check_utf8 set to false" do
    parser = Yajl::Parser.new(:check_utf8 => false)
    parser.parse("[\"#{"\201\203"}\"]").inspect
  end

  it "should parse using it's class method, from an IO" do
    io = StringIO.new('{"key": 1234}')
    expect(Yajl::Parser.parse(io)).to eq({"key" => 1234})
  end

  it "rejects explicit nil options when parsing a String" do
    expect { Yajl::Parser.parse('{}', nil) }.to raise_error(TypeError)
  end

  it "rejects explicit nil options when parsing an IO" do
    expect { Yajl::Parser.parse(StringIO.new('{}'), nil) }.to raise_error(TypeError)
  end

  it "passes an options hash to a parser subclass even when options are omitted" do
    parser = Class.new(Yajl::Parser) do
      def self.new(options)
        options[:symbolize_keys] = true
        super
      end
    end

    expect(parser.parse('{"key":1}')).to eq({:key => 1})
  end

  it "should parse using it's class method, from a string with symbolized keys" do
    expect(Yajl::Parser.parse('{"key": 1234}', :symbolize_keys => true)).to eq({:key => 1234})
  end

  it "should let the GC free symbolized keys" do
    options = {:symbolize_keys => true}
    parsers = {
      :short => lambda { |json| Yajl::Parser.parse(json, options) },
      :long => lambda { |json| Yajl::Parser.parse(json + " " * 100, options) },
      :io => lambda { |json| Yajl::Parser.parse(StringIO.new(json), options) },
      :chunk => lambda { |json| Yajl::Parser.new(options).tap { |parser| parser.on_parse_complete = lambda { |_| } } << json }
    }
    parsers.each do |name, parse|
      before = Symbol.all_symbols.size
      5_000.times { |i| parse.call(%({"gc_#{name}_#{i}": 1})) }
      GC.start
      expect(Symbol.all_symbols.size - before).to be < 2_500
    end
  end

  it "should parse using it's class method, from a utf-8 string with multibyte characters, with symbolized keys" do
    expect(Yajl::Parser.parse('{"日本語": 1234}', :symbolize_keys => true)).to eq({:"日本語" => 1234})
  end

  it "should parse using it's class method, from a string" do
    expect(Yajl::Parser.parse('{"key": 1234}')).to eq({"key" => 1234})
  end

  it "keeps all pending values when a small document outgrows either parser stack" do
    [127, 128, 129].each do |n|
      values = {"values" => Array.new(n, 0) << {"tail" => [1]}}
      expect(Yajl::Parser.parse(Yajl.dump(values))).to eq(values)
    end
    [63, 64, 65].each do |n|
      obj = n.times.each_with_object({}) { |i, h| h[i.to_s] = i }
      expect(Yajl::Parser.parse(Yajl.dump(obj))).to eq(obj)
      expect(Yajl::Parser.parse("[" * n + "0" + "]" * n)).to eq(n.times.inject(0) { |v, _| [v] })
    end
  end

  it "keeps options, escaped keys and mutable values independent across small parses" do
    input = '{"a\u0000b":"text","a\u0000c":2,"é":3,"a\u0000c":4}'
    obj = Yajl::Parser.parse(input)
    obj["a\0b"].replace("changed")
    expect(Yajl::Parser.parse(input, :symbolize_keys => true)).to eq(
      {:"a\0b" => "text", :"a\0c" => 4, :é => 3})
    [4095, 4096, 4097].each do |len|
      parsed = Yajl::Parser.parse(input + " " * (len - input.bytesize))
      expect(parsed).to eq({"a\0b" => "text", "a\0c" => 4, "é" => 3})
      expect(parsed.keys).to all(be_frozen)
    end
  end

  if GC.method(:start).parameters.include?([:key, :global])
    it "keeps cached keys alive across Ractor-local and global GC" do
      # Ruby 4.1 only performs a local collection while another Ractor is running.
      other = Ractor.new { Ractor.receive }
      input = '{"café_42":1,"record_42":2}'
      Yajl::Parser.parse(input)
      GC.start(global: false)
      GC.start(global: true)

      parsed = Yajl::Parser.parse(input)
      expect(Yajl::Encoder.encode(parsed)).to eq(input)
      expect(parsed.keys).to all(be_frozen)
    ensure
      other.send(nil).join if other
    end
  end

  it "distinguishes short integers from fractions, exponents and larger integers" do
    input = '[0,-0,-999999999999999999,1000000000000000000,0.25,1E3,-2e-1,5]'
    values = Yajl::Parser.parse(input)
    expect(values).to eql([0, 0, -999999999999999999, 1000000000000000000, 0.25, 1000.0, -0.2, 5])
    expect(Yajl::Parser.parse("-123")).to eql(-123)
  end

  it "resumes normal parsing after a run of small array integers" do
    prefix = '[0, 1,999999999,'
    {'1000000000' => 1000000000, '-2' => -2, '3.5' => 3.5, '4e2' => 400.0,
     '/* next */5' => 5, '[6,7]' => [6, 7], 'null' => nil}.each do |token, value|
      input = prefix + token + ',8,9,10,11,12]'
      expect(Yajl::Parser.parse(input)).to eql([0, 1, 999999999, value, 8, 9, 10, 11, 12])
    end
  end

  it "rejects malformed numbers and missing values after array integers" do
    ['01', '1e', '1.', '', '+1'].each do |token|
      expect { Yajl::Parser.parse("[1,2,#{token},3,4,5,6,7,8]") }.to raise_error(Yajl::ParseError)
    end
    expect { Yajl::Parser.parse('[999999999,]') }.to raise_error(Yajl::ParseError)
  end

  it "should parse using it's class method, from a string with a block" do
    output = nil
    Yajl::Parser.parse('{"key": 1234}') do |obj|
      output = obj
    end
    expect(output).to eq({"key" => 1234})
  end

  it "should parse numbers greater than 2,147,483,648" do
    expect(Yajl::Parser.parse("{\"id\": 2147483649}")).to eql({"id" => 2147483649})
    expect(Yajl::Parser.parse("{\"id\": 5687389800}")).to eql({"id" => 5687389800})
    expect(Yajl::Parser.parse("{\"id\": 1046289770033519442869495707521600000000}")).to eql({"id" => 1046289770033519442869495707521600000000})
  end

  it "should parse floats with any number of digits as Float() does" do
    digits = "1234567890987654321012345"
    ["", "0", "00"].each do |zeros|
      ["0", "7", "65", "123456789012"].each do |int|
        (1..digits.size).each do |n|
          ["", "e5", "E-7"].each do |exp|
            text = "-#{int}.#{zeros}#{digits[0, n]}#{exp}"
            expect(Yajl::Parser.parse("[#{text}]")).to eql([Float(text)])
            expect(Yajl::Parser.parse(text)).to eql(Float(text))
          end
        end
      end
    end
  end

  it "should reject a stray character at any place in a fraction" do
    (0..16).each do |i|
      ["/", ":", "x", "-", "."].each do |char|
        text = "1.12345678901234567"
        text[2 + i] = char
        expect { Yajl::Parser.parse("[#{text}]") }.to raise_error(Yajl::ParseError)
      end
    end
  end

  describe "streams of numbers" do
    it "should yield every number" do
      results = []
      Yajl::Parser.new.parse("1 2.5 -3 4e2 ") { |value| results << value }
      expect(results).to eq([1, 2.5, -3, 400.0])
    end

    it "should keep numbers separate from other values" do
      results = []
      Yajl::Parser.new.parse('1 "a" 2 null 3 [4] 5') { |value| results << value }
      expect(results).to eq([1, "a", 2, nil, 3, [4], 5])
    end

    it "should yield numbers fed in through <<" do
      results = []
      parser = Yajl::Parser.new
      parser.on_parse_complete = proc { |value| results << value }
      parser << "1 2 "
      parser << "3 "
      expect(results).to eq([1, 2, 3])
    end

    it "should still parse a single number" do
      expect(Yajl::Parser.parse("1")).to eq(1)
      expect(Yajl::Parser.parse("1.5 ")).to eq(1.5)
    end
  end

  [42, 1.5, :symbol, Object.new, []].each do |chunk|
    it "should raise rather than crash when given #{chunk.class} as a chunk" do
      parser = Yajl::Parser.new
      parser.on_parse_complete = proc { }
      expect { parser << chunk }.to raise_error(Yajl::ParseError, /must be a string/)
    end
  end

  it "should stop at the end of ARGF, which returns an empty string there rather than nil" do
    Tempfile.create("yajl") do |file|
      file.write('{"key": 1234}')
      file.close

      argf = ARGF.class.new(file.path)
      expect(Timeout.timeout(5) { Yajl::Parser.parse(argf) }).to eq({"key" => 1234})
    end
  end

  it "should stop reading from an IO when the buffer size is 0" do
    expect(Timeout.timeout(5) { Yajl::Parser.parse(StringIO.new("[1]"), {}, 0) }).to be_nil
  end

  context "with Encoding.default_internal" do
    around do |example|
      original = Encoding.default_internal
      begin
        silence_warnings { example.run }
      ensure
        silence_warnings { Encoding.default_internal = original }
      end
    end

    it "should encode non-ascii symbols in utf-8" do
      parsed = Yajl::Parser.parse('{"曦": 1234}', :symbolize_keys => true)
      expect(parsed.keys.fetch(0).encoding).to eq(Encoding::UTF_8)
    end

    it "should return strings and hash keys in utf-8 if Encoding.default_internal is nil" do
      Encoding.default_internal = nil
      expect(Yajl::Parser.parse('{"key": "value"}').keys.first.encoding).to eql(Encoding.find('utf-8'))
      expect(Yajl::Parser.parse('{"key": "value"}').values.first.encoding).to eql(Encoding.find('utf-8'))
    end

    it "should return strings and hash keys encoded as specified in Encoding.default_internal if it's set" do
      Encoding.default_internal = Encoding.find('utf-8')
      expect(Yajl::Parser.parse('{"key": "value"}').keys.first.encoding).to eql(Encoding.default_internal)
      expect(Yajl::Parser.parse('{"key": "value"}').values.first.encoding).to eql(Encoding.default_internal)
      Encoding.default_internal = Encoding.find('us-ascii')
      expect(Yajl::Parser.parse('{"key": "value"}').keys.first.encoding).to eql(Encoding.default_internal)
      expect(Yajl::Parser.parse('{"key": "value"}').values.first.encoding).to eql(Encoding.default_internal)
    end
  end
end

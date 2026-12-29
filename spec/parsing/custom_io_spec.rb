require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
require 'stringio'
require 'timeout'

describe "Parsing from an IO-like object" do
  # Calls the block for each read, with the buffer.
  def reader(&block)
    Object.new.tap { |io| io.define_singleton_method(:read) { |_size, buffer| block.call(buffer) } }
  end

  def own_strings(*chunks)
    reader { chunks.shift }
  end

  # Fills the buffer, but returns something else.
  def filling(result, *chunks)
    reader { |buffer| (chunk = chunks.shift) && (buffer.replace(chunk); result) }
  end

  parsers = {
    "Parser"               => proc { |io| Yajl::Parser.new.parse(io) },
    "Parser with a block"  => proc { |io| values = []; Yajl::Parser.new.parse(io) { |value| values << value }; values.first },
    "Projector"            => proc { |io| Yajl::Projector.new(io).project(nil) }
  }

  parsers.each do |name, parse|
    context "with #{name}" do
      it "should use a String that #read returns instead of filling the buffer" do
        expect(parse.call(own_strings('{"a":', '[1,"b', 'c"]}'))).to eq("a" => [1, "bc"])
        expect(parse.call(own_strings('{"a":'.freeze, "1}".freeze))).to eq("a" => 1)
        long = "x" * 20_000
        expect(parse.call(own_strings(%(["#{long}",), '2]'))).to eq([long, 2])
      end

      it "should use the returned String when the buffer has something else in it" do
        chunks = ['[1,', '2]']
        io = reader { |buffer| buffer.replace("not JSON"); chunks.shift }
        expect(parse.call(io)).to eq([1, 2])
      end

      it "should not change the String that #read returns" do
        chunks = ['{"a":', '1}']
        copies = chunks.map(&:dup)
        parse.call(own_strings(*chunks))
        expect(chunks).to eq(copies)
      end

      it "should use the buffer when #read fills it and returns something else" do
        expect(parse.call(filling(true, '{"a":', '1}'))).to eq("a" => 1)
        expect(parse.call(filling(3, '[1,', '2]'))).to eq([1, 2])
      end

      it "should raise when #read neither fills the buffer nor returns a String" do
        results = [true]
        expect { parse.call(reader { results.shift }) }.to raise_error(Yajl::ParseError)
      end
    end
  end

  it "should give #read a buffer of the requested size with nothing in it" do
    buffers = []
    io = reader { |buffer| buffers << buffer.dup; nil }
    Yajl::Parser.new.parse(io, 5000)
    expect { Yajl::Projector.new(io, 6000).project(nil) }.to raise_error(Yajl::ParseError)
    expect(buffers).to eq(["\0" * 5000, "\0" * 6000])
  end

  it "should stop projecting when #read returns nil and leaves the last chunk in the buffer" do
    chunks = ['[1,', '2,']
    io = reader { |buffer| (chunk = chunks.shift) && buffer.replace(chunk) }
    expect { Timeout.timeout(5) { Yajl::Projector.new(io).project(nil) } }.to raise_error(Yajl::ParseError, /eof/)
  end
end

describe "Changing the input while it's parsed" do
  changes = {
    "clears"    => proc { |string| string.clear },
    "overwrites" => proc { |string| string.replace("z" * string.bytesize) },
    "grows"     => proc { |string| string << "z" * 100_000 }
  }
  documents = ['[1]["abc"][3]', '[1]["' + "a" * 5000 + '"]["end"]']

  changes.each do |verb, change|
    it "should parse the String as it was when a callback #{verb} it" do
      documents.each do |json|
        expected = []
        Yajl::Parser.new.parse(json) { |value| expected << value }

        values = []
        input = json.dup
        Yajl::Parser.new.parse(input) { |value| values << value; change.call(input) if values.size == 1 }
        expect(values).to eq(expected)

        values = []
        input = json.dup
        parser = Yajl::Parser.new
        parser.on_parse_complete = lambda { |value| values << value; change.call(input) if values.size == 1 }
        parser << input
        expect(values).to eq(expected)
      end
    end

    it "should parse a chunk as it was when a callback #{verb} what #read returned" do
      documents.each do |json|
        [true, false].each do |own|
          values = []
          chunk = nil
          io = Object.new
          io.define_singleton_method(:read) do |_size, buffer|
            chunk = chunk ? nil : (own ? json.dup : buffer.replace(json))
          end
          Yajl::Parser.new.parse(io) { |value| values << value; change.call(chunk) if values.size == 1 }
          expect(values.size).to eq(3)
          expect(values.last).to eq(json.end_with?("[3]") ? [3] : ["end"])
        end
      end
    end
  end

  it "should project a value as it was read when the schema changes the buffer" do
    buffer = nil
    io = Object.new
    io.define_singleton_method(:read) { |_size, given| buffer ? nil : (buffer = given).replace('{"a":') }
    seen = []
    schema = Class.new(Hash) { def key?(_key); true; end }.new { |_hash, key| seen << key; buffer.replace('"later"}'); nil }
    # The value comes after the change, so it isn't read from bytes that are gone.
    expect { Yajl::Projector.new(io).project(schema) }.to raise_error(Yajl::ParseError)
    expect(seen).to eq(["a"])
  end
end

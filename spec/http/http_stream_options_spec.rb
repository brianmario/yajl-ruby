require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')
require 'yajl/gzip'
require 'yajl/deflate'
require 'yajl/http_stream'
require 'socket'
require 'stringio'

describe "Passing options to HttpStream instance methods" do
  before(:all) do
    @stream = Yajl::HttpStream.new
  end

  it "should not create a new socket it one is provided" do
    expect(TCPSocket).not_to receive(:new)
    options = {:socket => :my_provided_socket}

    @stream.send(:initialize_socket, URI.parse("http://google.com"), options)

    expect(options[:socket]).to eq(:my_provided_socket)
  end

  it "should create a new socket if one is not provided" do
    expect(TCPSocket).to receive(:new).with("google.com", 80).and_return( :tcp_socket )
    options = {}

    @stream.send(:initialize_socket, URI.parse("http://google.com"), options)

    expect(options[:socket]).to eq(:tcp_socket)
  end
end

describe "The request HttpStream sends" do
  def sent_by(uri, method, *args)
    socket = StringIO.new("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{}".dup)
    request = nil
    socket.define_singleton_method(:write) { |data| request = data.b }
    Yajl::HttpStream.send(method, uri, *args[0..-2], args[-1].merge(:socket => socket))
    request.split("\r\n\r\n", 2)
  end

  it "should have all headers before the blank line" do
    login = "someone:" + "long-password-" * 10
    head, body = sent_by("http://#{login}@example.test/items", :get, :headers => {"X-Last" => "yes"})
    lines = head.split("\r\n")

    expect(lines).to include("Authorization: Basic #{[login].pack('m0')}")
    expect(lines.grep(/^Accept-Encoding: [a-z0-9,]+$/).size).to eq(1)
    expect(lines.last).to eq("X-Last: yes")
    expect(body).to eq("")
  end

  it "should count Content-Length in bytes" do
    [:post, :put].each do |method|
      head, body = sent_by("http://example.test/items", method, '{"a":"é"}', {})
      expect(body).to eq('{"a":"é"}'.b)
      expect(head.split("\r\n")).to include("Content-Length: 10")
    end
  end
end
